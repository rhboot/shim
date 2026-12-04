// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * verify.c - verification routines for UEFI Secure Boot
 * Copyright Peter Jones <pjones@redhat.com>
 * Copyright Matthew Garrett
 *
 * Significant portions of this code are derived from Tianocore
 * (http://tianocore.sf.net) and are Copyright 2009-2012 Intel
 * Corporation.
 */

#include "shim.h"

#include <openssl/err.h>
#include <crypto/err.h>
#include <crypto/comperr.h>
#include <crypto/ocsperr.h>
#include <openssl/bn.h>
#include <openssl/dh.h>
#include <openssl/ocsp.h>
#include <openssl/pkcs12.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/rsa.h>

#include <internal/dso.h>
#include <openssl/objects.h>
#include <Library/BaseCryptLib.h>

#define OID_EKU_MODSIGN "1.3.6.1.4.1.2312.16.1.2"

typedef enum {
	DATA_FOUND,
	DATA_NOT_FOUND,
	VAR_NOT_FOUND
} CHECK_STATUS;

void
init_openssl(void)
{
	OPENSSL_init();
	ossl_err_load_crypto_strings();
}

static void
drain_openssl_errors(void)
{
	unsigned long err = -1;
	while (err != 0)
		err = ERR_get_error();
}

/*
 * Read the PE image digest algorithm from the unauthenticated CMS envelope.
 * The result is ONLY a selection hint. AuthenticodeVerify() must still
 * authenticate the CMS and compare the actual PE image digest.
 *
 * SpcIndirectDataContent ::= SEQUENCE {
 *     data          SpcAttributeTypeAndOptionalValue,
 *     messageDigest DigestInfo
 * }
 */
static EFI_STATUS
get_authenticode_pe_digest_algorithm(const UINT8 *der, UINTN der_size,
				     int *digest_nid, UINTN *digest_size)
{
	const unsigned char *p;
	const unsigned char *end;
	PKCS7 *p7 = NULL;
	ASN1_OBJECT *spc_oid = NULL;
	ASN1_TYPE *content;
	STACK_OF(ASN1_TYPE) *fields = NULL;
	ASN1_TYPE *digest_field;
	unsigned char *digest_der = NULL;
	unsigned char *write_ptr;
	int digest_der_len;
	X509_SIG *digest_info = NULL;
	const X509_ALGOR *alg = NULL;
	const ASN1_OCTET_STRING *digest = NULL;
	const ASN1_OBJECT *oid = NULL;
	UINTN expected_size;
	int nid;
	EFI_STATUS status = EFI_INVALID_PARAMETER;

	if (!der || !digest_nid || !digest_size || der_size > LONG_MAX)
		return EFI_INVALID_PARAMETER;

	*digest_nid = NID_undef;
	*digest_size = 0;

	p = der;
	p7 = d2i_PKCS7(NULL, &p, (long)der_size);
	if (!p7 || p != der + der_size || !PKCS7_type_is_signed(p7) ||
	    !p7->d.sign || !p7->d.sign->contents)
		goto out;

	/* The encapsulated content must be SpcIndirectDataContent. */
	spc_oid = OBJ_txt2obj("1.3.6.1.4.1.311.2.1.4", 1);
	if (!spc_oid || !p7->d.sign->contents->type ||
	    OBJ_cmp(p7->d.sign->contents->type, spc_oid) != 0)
		goto out;

	content = p7->d.sign->contents->d.other;
	if (!content || content->type != V_ASN1_SEQUENCE ||
	    !content->value.sequence || content->value.sequence->length <= 0)
		goto out;

	p = content->value.sequence->data;
	end = p + content->value.sequence->length;
	fields = d2i_ASN1_SEQUENCE_ANY(NULL, &p,
				       content->value.sequence->length);
	if (!fields || p != end || sk_ASN1_TYPE_num(fields) != 2)
		goto out;

	digest_field = sk_ASN1_TYPE_value(fields, 1);
	if (!digest_field || digest_field->type != V_ASN1_SEQUENCE ||
	    !digest_field->value.sequence)
		goto out;

	/*
	 * ASN1_TYPE stores a parsed SEQUENCE in an ASN1_STRING. Do not
	 * assume its data pointer is a complete DER TLV: serialize it
	 * explicitly before passing it to the DigestInfo decoder.
	 */
	digest_der_len = i2d_ASN1_TYPE(digest_field, NULL);
	if (digest_der_len <= 0)
		goto out;
	digest_der = OPENSSL_malloc((size_t)digest_der_len);
	if (!digest_der) {
		status = EFI_OUT_OF_RESOURCES;
		goto out;
	}
	write_ptr = digest_der;
	if (i2d_ASN1_TYPE(digest_field, &write_ptr) != digest_der_len ||
	    write_ptr != digest_der + digest_der_len)
		goto out;

	p = digest_der;
	digest_info = d2i_X509_SIG(NULL, &p, digest_der_len);
	if (!digest_info || p != digest_der + digest_der_len)
		goto out;

	X509_SIG_get0(digest_info, &alg, &digest);
	if (!alg || !digest)
		goto out;
	X509_ALGOR_get0(&oid, NULL, NULL, alg);
	if (!oid)
		goto out;
	nid = OBJ_obj2nid(oid);
	switch (nid) {
	case NID_sha1:
		expected_size = SHA1_DIGEST_SIZE;
		break;
	case NID_sha256:
		expected_size = SHA256_DIGEST_SIZE;
		break;
	case NID_sha384:
		expected_size = SHA384_DIGEST_SIZE;
		break;
	case NID_sha512:
		expected_size = SHA512_DIGEST_SIZE;
		break;
	default:
		status = EFI_UNSUPPORTED;
		goto out;
	}
	if (digest->length != (int)expected_size)
		goto out;

	*digest_nid = nid;
	*digest_size = expected_size;
	status = EFI_SUCCESS;
out:
	X509_SIG_free(digest_info);
	OPENSSL_free(digest_der);
	sk_ASN1_TYPE_pop_free(fields, ASN1_TYPE_free);
	ASN1_OBJECT_free(spc_oid);
	PKCS7_free(p7);
	return status;
}

static BOOLEAN
verify_x509(UINT8 *Cert, UINTN CertSize)
{
	UINTN length;

	if (!Cert || CertSize < 4)
		return FALSE;

	/*
	 * A DER encoding x509 certificate starts with SEQUENCE(0x30),
	 * the number of length bytes, and the number of value bytes.
	 * The size of a x509 certificate is usually between 127 bytes
	 * and 64KB. For convenience, assume the number of value bytes
	 * is 2, i.e. the second byte is 0x82.
	 */
	if (Cert[0] != 0x30 || Cert[1] != 0x82) {
		dprint(L"cert[0:1] is [%02x%02x], should be [%02x%02x]\n",
		       Cert[0], Cert[1], 0x30, 0x82);
		return FALSE;
	}

	length = Cert[2]<<8 | Cert[3];
	if (length != (CertSize - 4)) {
		dprint(L"Cert length is %ld, expecting %ld\n",
		       length, CertSize);
		return FALSE;
	}

	return TRUE;
}

static BOOLEAN
verify_eku(UINT8 *Cert, UINTN CertSize)
{
	X509 *x509;
	CONST UINT8 *Temp = Cert;
	EXTENDED_KEY_USAGE *eku;
	ASN1_OBJECT *module_signing;

        module_signing = OBJ_nid2obj(OBJ_create(OID_EKU_MODSIGN,
                                                "modsign-eku",
                                                "modsign-eku"));

	x509 = d2i_X509 (NULL, &Temp, (long) CertSize);
	if (x509 != NULL) {
		bool found = false;
		eku = X509_get_ext_d2i(x509, NID_ext_key_usage, NULL, NULL);

		if (eku) {
			int i = 0;
			for (i = 0; i < sk_ASN1_OBJECT_num(eku); i++) {
				ASN1_OBJECT *key_usage = sk_ASN1_OBJECT_value(eku, i);

				if (OBJ_cmp(module_signing, key_usage) == 0)
					found = true;
			}
			EXTENDED_KEY_USAGE_free(eku);
		}

		X509_free(x509);
		if (found)
			return FALSE;
	}

	return TRUE;
}

static CHECK_STATUS
check_db_cert_in_ram(EFI_SIGNATURE_LIST *CertList, UINTN dbsize,
                     WIN_CERTIFICATE_EFI_PKCS *data, SHALIST *sha_list,
                     CHAR16 *dbname, EFI_GUID guid)
{
	EFI_SIGNATURE_DATA *Cert;
	UINTN CertSize;
	BOOLEAN IsFound = FALSE;
	EFI_STATUS efi_status;
	int pe_digest_nid;
	UINTN pe_digest_size;
	const UINT8 *pe_hash = NULL;
	int i = 0;

	/*
	 * Determine the PE digest algorithm from
	 * SpcIndirectDataContent, once per signature.
	 */

	if (!data || !sha_list ||
		data->Hdr.dwLength < sizeof(data->Hdr))
		return DATA_NOT_FOUND;

	efi_status = get_authenticode_pe_digest_algorithm(
		data->CertData,
		data->Hdr.dwLength - sizeof(data->Hdr),
		&pe_digest_nid,
		&pe_digest_size
	);

	if (EFI_ERROR(efi_status)) {
		dprint(L"Cannot determine Authenticode PE digest\n");
		return DATA_NOT_FOUND;
	}

	switch (pe_digest_nid) {
	case NID_sha1:
		pe_hash = sha_list->sha1hash;
		if (pe_digest_size != SHA1_DIGEST_SIZE)
			return DATA_NOT_FOUND;
		break;

	case NID_sha256:
		pe_hash = sha_list->sha256hash;
		if (pe_digest_size != SHA256_DIGEST_SIZE)
			return DATA_NOT_FOUND;
		break;

	case NID_sha384:
		pe_hash = sha_list->sha384hash;
		if (pe_digest_size != SHA384_DIGEST_SIZE)
			return DATA_NOT_FOUND;
		break;

	case NID_sha512:
		pe_hash = sha_list->sha512hash;
		if (pe_digest_size != SHA512_DIGEST_SIZE)
			return DATA_NOT_FOUND;
		break;

	default:
		dprint(L"Unsupported Authenticode PE digest: %d\n",
			pe_digest_nid);
		return DATA_NOT_FOUND;
	}

	while ((dbsize > 0) && (dbsize >= CertList->SignatureListSize)) {
		if (CompareGuid (&CertList->SignatureType, &EFI_CERT_TYPE_X509_GUID)) {
			Cert = (EFI_SIGNATURE_DATA *) ((UINT8 *) CertList + sizeof (EFI_SIGNATURE_LIST) + CertList->SignatureHeaderSize);
			CertSize = CertList->SignatureSize - sizeof(EFI_GUID);
			dprint(L"trying to verify cert %d (%s)\n", i, dbname);
			if (verify_x509(Cert->SignatureData, CertSize)) {
				if (verify_eku(Cert->SignatureData, CertSize)) {
					drain_openssl_errors();
					IsFound = AuthenticodeVerify (data->CertData,
								      data->Hdr.dwLength - sizeof(data->Hdr),
								      Cert->SignatureData,
								      CertSize,
								      pe_hash, pe_digest_size);
					if (IsFound) {
						dprint(L"AuthenticodeVerify() succeeded: %d\n", IsFound);
						tpm_measure_variable(dbname, guid, CertList->SignatureSize, Cert);
						drain_openssl_errors();
						return DATA_FOUND;
					} else {
						LogError(L"AuthenticodeVerify(): %d\n", IsFound);
					}
				}
			} else if (verbose) {
				console_print(L"Not a DER encoded x.509 Certificate");
				dprint(L"cert:\n");
				dhexdumpat(Cert->SignatureData, CertSize, 0);
			}
		}

		dbsize -= CertList->SignatureListSize;
		CertList = (EFI_SIGNATURE_LIST *) ((UINT8 *) CertList + CertList->SignatureListSize);
		i += 1;
	}

	return DATA_NOT_FOUND;
}

static CHECK_STATUS
check_db_cert(CHAR16 *dbname, EFI_GUID guid, WIN_CERTIFICATE_EFI_PKCS *data,
              SHALIST *sha_list)
{
	CHECK_STATUS rc;
	EFI_STATUS efi_status;
	EFI_SIGNATURE_LIST *CertList;
	UINTN dbsize = 0;
	UINT8 *db;

	efi_status = get_variable(dbname, &db, &dbsize, guid);
	if (EFI_ERROR(efi_status))
		return VAR_NOT_FOUND;

	CertList = (EFI_SIGNATURE_LIST *)db;

	rc = check_db_cert_in_ram(CertList, dbsize, data, sha_list, dbname, guid);

	FreePool(db);

	return rc;
}

/*
 * Check a hash against an EFI_SIGNATURE_LIST in a buffer
 */
static CHECK_STATUS
check_db_hash_in_ram(EFI_SIGNATURE_LIST *CertList, UINTN dbsize, UINT8 *data,
                     int SignatureSize, EFI_GUID CertType, CHAR16 *dbname,
                     EFI_GUID guid)
{
	EFI_SIGNATURE_DATA *Cert;
	UINTN CertCount, Index;
	BOOLEAN IsFound = FALSE;

	while ((dbsize > 0) && (dbsize >= CertList->SignatureListSize)) {
		CertCount = (CertList->SignatureListSize -sizeof (EFI_SIGNATURE_LIST) - CertList->SignatureHeaderSize) / CertList->SignatureSize;
		Cert = (EFI_SIGNATURE_DATA *) ((UINT8 *) CertList + sizeof (EFI_SIGNATURE_LIST) + CertList->SignatureHeaderSize);
		if (CompareGuid(&CertList->SignatureType, &CertType)) {
			for (Index = 0; Index < CertCount; Index++) {
				if (CompareMem (Cert->SignatureData, data, SignatureSize) == 0) {
					//
					// Find the signature in database.
					//
					IsFound = TRUE;
					tpm_measure_variable(dbname, guid, CertList->SignatureSize, Cert);
					break;
				}

				Cert = (EFI_SIGNATURE_DATA *) ((UINT8 *) Cert + CertList->SignatureSize);
			}
			if (IsFound) {
				break;
			}
		}

		dbsize -= CertList->SignatureListSize;
		CertList = (EFI_SIGNATURE_LIST *) ((UINT8 *) CertList + CertList->SignatureListSize);
	}

	if (IsFound)
		return DATA_FOUND;

	return DATA_NOT_FOUND;
}

/*
 * Check a hash against an EFI_SIGNATURE_LIST in a UEFI variable
 */
static CHECK_STATUS
check_db_hash(CHAR16 *dbname, EFI_GUID guid, UINT8 *data, int SignatureSize,
              EFI_GUID CertType)
{
	EFI_STATUS efi_status;
	EFI_SIGNATURE_LIST *CertList;
	UINTN dbsize = 0;
	UINT8 *db;

	efi_status = get_variable(dbname, &db, &dbsize, guid);
	if (EFI_ERROR(efi_status)) {
		return VAR_NOT_FOUND;
	}

	CertList = (EFI_SIGNATURE_LIST *)db;

	CHECK_STATUS rc = check_db_hash_in_ram(CertList, dbsize, data,
					       SignatureSize, CertType,
					       dbname, guid);
	FreePool(db);
	return rc;
}

/*
 * Check whether the binary signature or hash are present in dbx or the
 * built-in denylist
 */
static EFI_STATUS
check_denylist(WIN_CERTIFICATE_EFI_PKCS *cert, SHALIST *sha_list)
{
	EFI_SIGNATURE_LIST *dbx = (EFI_SIGNATURE_LIST *)vendor_deauthorized;

	if (check_db_hash_in_ram(dbx, vendor_deauthorized_size, sha_list->sha512hash,
			SHA512_DIGEST_SIZE, EFI_CERT_SHA512_GUID, L"dbx",
			EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		LogError(L"binary sha512hash found in vendor dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash_in_ram(dbx, vendor_deauthorized_size, sha_list->sha384hash,
			SHA384_DIGEST_SIZE, EFI_CERT_SHA384_GUID, L"dbx",
			EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		LogError(L"binary sha384hash found in vendor dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash_in_ram(dbx, vendor_deauthorized_size, sha_list->sha256hash,
			SHA256_DIGEST_SIZE, EFI_CERT_SHA256_GUID, L"dbx",
			EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		LogError(L"binary sha256hash found in vendor dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash_in_ram(dbx, vendor_deauthorized_size, sha_list->sha1hash,
				 SHA1_DIGEST_SIZE, EFI_CERT_SHA1_GUID, L"dbx",
				 EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		LogError(L"binary sha1hash found in vendor dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (cert &&
	    check_db_cert_in_ram(dbx, vendor_deauthorized_size, cert, sha_list, L"dbx",
				 EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		LogError(L"cert shahash found in vendor dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash(L"dbx", EFI_SECURE_BOOT_DB_GUID, sha_list->sha512hash,
			  SHA512_DIGEST_SIZE, EFI_CERT_SHA512_GUID) == DATA_FOUND) {
		LogError(L"binary sha512hash found in system dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash(L"dbx", EFI_SECURE_BOOT_DB_GUID, sha_list->sha384hash,
			  SHA384_DIGEST_SIZE, EFI_CERT_SHA384_GUID) == DATA_FOUND) {
		LogError(L"binary sha384hash found in system dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash(L"dbx", EFI_SECURE_BOOT_DB_GUID, sha_list->sha256hash,
			  SHA256_DIGEST_SIZE, EFI_CERT_SHA256_GUID) == DATA_FOUND) {
		LogError(L"binary sha256hash found in system dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash(L"dbx", EFI_SECURE_BOOT_DB_GUID, sha_list->sha1hash,
			  SHA1_DIGEST_SIZE, EFI_CERT_SHA1_GUID) == DATA_FOUND) {
		LogError(L"binary sha1hash found in system dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (cert &&
	    check_db_cert(L"dbx", EFI_SECURE_BOOT_DB_GUID,
			  cert, sha_list) == DATA_FOUND) {
		LogError(L"cert found in system dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash(L"MokListX", SHIM_LOCK_GUID, sha_list->sha512hash,
			  SHA512_DIGEST_SIZE, EFI_CERT_SHA512_GUID) == DATA_FOUND) {
		LogError(L"binary sha512hash found in Mok dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash(L"MokListX", SHIM_LOCK_GUID, sha_list->sha384hash,
			  SHA384_DIGEST_SIZE, EFI_CERT_SHA384_GUID) == DATA_FOUND) {
		LogError(L"binary sha384hash found in Mok dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (check_db_hash(L"MokListX", SHIM_LOCK_GUID, sha_list->sha256hash,
			  SHA256_DIGEST_SIZE, EFI_CERT_SHA256_GUID) == DATA_FOUND) {
		LogError(L"binary sha256hash found in Mok dbx\n");
		return EFI_SECURITY_VIOLATION;
	}
	if (cert &&
	    check_db_cert(L"MokListX", SHIM_LOCK_GUID,
			  cert, sha_list) == DATA_FOUND) {
		LogError(L"cert shahash found in Mok dbx\n");
		return EFI_SECURITY_VIOLATION;
	}

	drain_openssl_errors();
	return EFI_SUCCESS;
}

static void
update_verification_method(verification_method_t method)
{
	if (verification_method == VERIFIED_BY_NOTHING)
		verification_method = method;
}

/*
 * Check whether the binary signature or hash are present in db or MokList
 */
static EFI_STATUS
check_allowlist(WIN_CERTIFICATE_EFI_PKCS *cert, SHALIST *sha_list)
{
	if (!ignore_db) {
		if (check_db_hash(L"db", EFI_SECURE_BOOT_DB_GUID, sha_list->sha512hash, SHA512_DIGEST_SIZE,
					EFI_CERT_SHA512_GUID) == DATA_FOUND) {
			update_verification_method(VERIFIED_BY_HASH);
			return EFI_SUCCESS;
		} else {
			LogError(L"check_db_hash(db, sha512hash) != DATA_FOUND\n");
		}
		if (check_db_hash(L"db", EFI_SECURE_BOOT_DB_GUID, sha_list->sha384hash, SHA384_DIGEST_SIZE,
					EFI_CERT_SHA384_GUID) == DATA_FOUND) {
			update_verification_method(VERIFIED_BY_HASH);
			return EFI_SUCCESS;
		} else {
			LogError(L"check_db_hash(db, sha384hash) != DATA_FOUND\n");
		}
		if (check_db_hash(L"db", EFI_SECURE_BOOT_DB_GUID, sha_list->sha256hash, SHA256_DIGEST_SIZE,
					EFI_CERT_SHA256_GUID) == DATA_FOUND) {
			update_verification_method(VERIFIED_BY_HASH);
			return EFI_SUCCESS;
		} else {
			LogError(L"check_db_hash(db, sha256hash) != DATA_FOUND\n");
		}
		if (check_db_hash(L"db", EFI_SECURE_BOOT_DB_GUID, sha_list->sha1hash, SHA1_DIGEST_SIZE,
					EFI_CERT_SHA1_GUID) == DATA_FOUND) {
			verification_method = VERIFIED_BY_HASH;
			update_verification_method(VERIFIED_BY_HASH);
			return EFI_SUCCESS;
		} else {
			LogError(L"check_db_hash(db, sha1hash) != DATA_FOUND\n");
		}
		if (cert && check_db_cert(L"db", EFI_SECURE_BOOT_DB_GUID, cert, sha_list)
					== DATA_FOUND) {
			verification_method = VERIFIED_BY_CERT;
			update_verification_method(VERIFIED_BY_CERT);
			return EFI_SUCCESS;
		} else if (cert) {
			LogError(L"check_db_cert(db, shahash) != DATA_FOUND\n");
		}
	}

#if defined(VENDOR_DB_FILE)
	EFI_SIGNATURE_LIST *db = (EFI_SIGNATURE_LIST *)vendor_db;

	if (check_db_hash_in_ram(db, vendor_db_size,
				 sha_list->sha512hash, SHA512_DIGEST_SIZE,
				 EFI_CERT_SHA512_GUID, L"vendor_db",
				 EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		verification_method = VERIFIED_BY_HASH;
		update_verification_method(VERIFIED_BY_HASH);
		return EFI_SUCCESS;
	} else {
		LogError(L"check_db_hash(vendor_db, sha512hash) != DATA_FOUND\n");
	}

	if (check_db_hash_in_ram(db, vendor_db_size,
				 sha_list->sha384hash, SHA384_DIGEST_SIZE,
				 EFI_CERT_SHA384_GUID, L"vendor_db",
				 EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		verification_method = VERIFIED_BY_HASH;
		update_verification_method(VERIFIED_BY_HASH);
		return EFI_SUCCESS;
	} else {
		LogError(L"check_db_hash(vendor_db, sha384hash) != DATA_FOUND\n");
	}

	if (check_db_hash_in_ram(db, vendor_db_size,
				 sha_list->sha256hash, SHA256_DIGEST_SIZE,
				 EFI_CERT_SHA256_GUID, L"vendor_db",
				 EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		verification_method = VERIFIED_BY_HASH;
		update_verification_method(VERIFIED_BY_HASH);
		return EFI_SUCCESS;
	} else {
		LogError(L"check_db_hash(vendor_db, sha256hash) != DATA_FOUND\n");
	}
	if (cert &&
	    check_db_cert_in_ram(db, vendor_db_size,
				 cert, sha_list, L"vendor_db",
				 EFI_SECURE_BOOT_DB_GUID) == DATA_FOUND) {
		verification_method = VERIFIED_BY_CERT;
		update_verification_method(VERIFIED_BY_CERT);
		return EFI_SUCCESS;
	} else if (cert) {
		LogError(L"check_db_cert(vendor_db, shahash) != DATA_FOUND\n");
	}
#endif

	if (check_db_hash(L"MokListRT", SHIM_LOCK_GUID, sha_list->sha512hash,
			  SHA512_DIGEST_SIZE, EFI_CERT_SHA512_GUID)
				== DATA_FOUND) {
		verification_method = VERIFIED_BY_HASH;
		update_verification_method(VERIFIED_BY_HASH);
		return EFI_SUCCESS;
	} else {
		LogError(L"check_db_hash(MokListRT, sha512hash) != DATA_FOUND\n");
	}

	if (check_db_hash(L"MokListRT", SHIM_LOCK_GUID, sha_list->sha384hash,
			  SHA384_DIGEST_SIZE, EFI_CERT_SHA384_GUID)
				== DATA_FOUND) {
		verification_method = VERIFIED_BY_HASH;
		update_verification_method(VERIFIED_BY_HASH);
		return EFI_SUCCESS;
	} else {
		LogError(L"check_db_hash(MokListRT, sha384hash) != DATA_FOUND\n");
	}

	if (check_db_hash(L"MokListRT", SHIM_LOCK_GUID, sha_list->sha256hash,
			  SHA256_DIGEST_SIZE, EFI_CERT_SHA256_GUID)
				== DATA_FOUND) {
		verification_method = VERIFIED_BY_HASH;
		update_verification_method(VERIFIED_BY_HASH);
		return EFI_SUCCESS;
	} else {
		LogError(L"check_db_hash(MokListRT, sha256hash) != DATA_FOUND\n");
	}
	if (cert && check_db_cert(L"MokListRT", SHIM_LOCK_GUID, cert, sha_list)
			== DATA_FOUND) {
		verification_method = VERIFIED_BY_CERT;
		update_verification_method(VERIFIED_BY_CERT);
		return EFI_SUCCESS;
	} else if (cert) {
		LogError(L"check_db_cert(MokListRT, shahash) != DATA_FOUND\n");
	}

	update_verification_method(VERIFIED_BY_NOTHING);
	return EFI_NOT_FOUND;
}

static EFI_STATUS
verify_one_signature(WIN_CERTIFICATE_EFI_PKCS *sig, SHALIST *sha_list,
		     int pe_digest_nid UNUSED,
		     UINTN pe_digest_size UNUSED)
{
	EFI_STATUS efi_status;
	UINT8 *hash_buffer UNUSED = NULL;
	/*
	 * Ensure that the binary isn't forbidden
	 */
	drain_openssl_errors();
	efi_status = check_denylist(sig, sha_list);
	if (EFI_ERROR(efi_status)) {
		perror(L"Binary is forbidden: %r\n", efi_status);
		PrintErrors();
		ClearErrors();
		crypterr(efi_status);
		return efi_status;
	}

	/*
	 * Check whether the binary is authorized in any of the firmware
	 * databases
	 */
	drain_openssl_errors();
	efi_status = check_allowlist(sig, sha_list);
	if (EFI_ERROR(efi_status)) {
		if (efi_status != EFI_NOT_FOUND) {
			dprint(L"check_allowlist(): %r\n", efi_status);
			PrintErrors();
			ClearErrors();
			crypterr(efi_status);
		}
	} else {
		drain_openssl_errors();
		return efi_status;
	}

	efi_status = EFI_NOT_FOUND;

#if defined(ENABLE_SHIM_CERT) || defined(VENDOR_CERT_FILE)
	switch (pe_digest_nid) {
		case NID_sha1:
			hash_buffer = sha_list->sha1hash;
			break;
		case NID_sha256:
			hash_buffer = sha_list->sha256hash;
			break;
		case NID_sha384:
			hash_buffer = sha_list->sha384hash;
			break;
		case NID_sha512:
			hash_buffer = sha_list->sha512hash;
			break;
		default:
			return EFI_UNSUPPORTED;
	}
#endif

#if defined(ENABLE_SHIM_CERT)
	/*
	 * Check against the shim build key
	 */
	drain_openssl_errors();
	if (build_cert && build_cert_size) {
		dprint("verifying against shim cert\n");
	}

	if (build_cert && build_cert_size &&
	    AuthenticodeVerify(sig->CertData,
		       sig->Hdr.dwLength - sizeof(sig->Hdr),
		       build_cert, build_cert_size, hash_buffer,
		       pe_digest_size)) {
		dprint(L"AuthenticodeVerify(shim_cert) succeeded\n");
		update_verification_method(VERIFIED_BY_CERT);
		tpm_measure_variable(L"Shim", SHIM_LOCK_GUID,
				     build_cert_size, build_cert);
		efi_status = EFI_SUCCESS;
		drain_openssl_errors();
		return efi_status;
	} else {
		dprint(L"AuthenticodeVerify(shim_cert) failed\n");
		PrintErrors();
		ClearErrors();
		crypterr(EFI_NOT_FOUND);
	}
#endif /* defined(ENABLE_SHIM_CERT) */

#if defined(VENDOR_CERT_FILE)
	/*
	 * And finally, check against shim's built-in key
	 */
	drain_openssl_errors();
	if (vendor_cert_size) {
		dprint("verifying against vendor_cert\n");
	}
	if (vendor_cert_size &&
	    AuthenticodeVerify(sig->CertData,
			       sig->Hdr.dwLength - sizeof(sig->Hdr),
			       vendor_cert, vendor_cert_size,
			       hash_buffer, pe_digest_size)) {
		dprint(L"AuthenticodeVerify(vendor_cert) succeeded\n");
		update_verification_method(VERIFIED_BY_CERT);
		tpm_measure_variable(L"Shim", SHIM_LOCK_GUID,
				     vendor_cert_size, vendor_cert);
		efi_status = EFI_SUCCESS;
		drain_openssl_errors();
		return efi_status;
	} else {
		dprint(L"AuthenticodeVerify(vendor_cert) failed\n");
		PrintErrors();
		ClearErrors();
		crypterr(EFI_NOT_FOUND);
	}
#endif /* defined(VENDOR_CERT_FILE) */

	return efi_status;
}

/*
 * Check that the signature is valid and matches the binary
 */
static EFI_STATUS
verify_buffer_authenticode (char *data, int datasize,
			    PE_COFF_LOADER_IMAGE_CONTEXT *context,
			    SHALIST *sha_list, bool parent_verified)
{
	EFI_STATUS ret_efi_status;
	size_t size = datasize;
	size_t offset = 0;
	unsigned int i = 0;

	if (datasize < 0)
		return EFI_INVALID_PARAMETER;

	/*
	 * Clear OpenSSL's error log, because we get some DSO unimplemented
	 * errors during its intialization, and we don't want those to look
	 * like they're the reason for validation failures.
	 */
	drain_openssl_errors();

	ret_efi_status = generate_hash(data, datasize, context, sha_list);
	if (EFI_ERROR(ret_efi_status)) {
		dprint(L"generate_hash: %r\n", ret_efi_status);
		PrintErrors();
		ClearErrors();
		crypterr(ret_efi_status);
		return ret_efi_status;
	}

	/*
	 * Ensure that the binary isn't forbidden by hash
	 */
	drain_openssl_errors();
	ret_efi_status = check_denylist(NULL, sha_list);
	if (EFI_ERROR(ret_efi_status)) {
//		perror(L"Binary is forbidden\n");
//		dprint(L"Binary is forbidden: %r\n", ret_efi_status);
		PrintErrors();
		ClearErrors();
		crypterr(ret_efi_status);
		return ret_efi_status;
	}

	if (parent_verified)
		return EFI_SUCCESS;

	/*
	 * Check whether the binary is authorized by hash in any of the
	 * firmware databases
	 */
	drain_openssl_errors();
	ret_efi_status = check_allowlist(NULL, sha_list);
	if (EFI_ERROR(ret_efi_status)) {
		LogError(L"check_allowlist(): %r\n", ret_efi_status);
		dprint(L"check_allowlist: %r\n", ret_efi_status);
		if (ret_efi_status != EFI_NOT_FOUND) {
			dprint(L"check_allowlist(): %r\n", ret_efi_status);
			PrintErrors();
			ClearErrors();
			crypterr(ret_efi_status);
			return ret_efi_status;
		}
	} else {
		drain_openssl_errors();
		return ret_efi_status;
	}

	if (context->SecDir->Size == 0) {
		dprint(L"No signatures found\n");
		return EFI_SECURITY_VIOLATION;
	}

	if (checked_add(context->SecDir->Size, context->SecDir->VirtualAddress, &offset) ||
	    offset > size) {
		perror(L"Certificate Database size is too large\n");
		return EFI_INVALID_PARAMETER;
	}

	offset = 0;
	ret_efi_status = EFI_NOT_FOUND;
	do {
		WIN_CERTIFICATE_EFI_PKCS *sig = NULL;
		size_t sz;

		sig = ImageAddress(data, size,
				   context->SecDir->VirtualAddress + offset);
		if (!sig)
			break;

		if ((uint64_t)(uintptr_t)&sig[1]
		    > (uint64_t)(uintptr_t)data + datasize) {
			perror(L"Certificate size is too large for secruity database");
			return EFI_INVALID_PARAMETER;
		}

		sz = offset + offsetof(WIN_CERTIFICATE_EFI_PKCS, Hdr.dwLength)
		     + sizeof(sig->Hdr.dwLength);
		if (sz > context->SecDir->Size) {
			perror(L"Certificate size is too large for secruity database");
			return EFI_INVALID_PARAMETER;
		}

		sz = sig->Hdr.dwLength;
		if (sz > context->SecDir->Size - offset) {
			perror(L"Certificate size is too large for secruity database");
			return EFI_INVALID_PARAMETER;
		}

		if (sz < sizeof(sig->Hdr)) {
			perror(L"Certificate size is too small for certificate data");
			return EFI_INVALID_PARAMETER;
		}

		if (sig->Hdr.wCertificateType == WIN_CERT_TYPE_PKCS_SIGNED_DATA) {
			EFI_STATUS efi_status;
			int pe_digest_nid = NID_undef;
			UINTN pe_digest_size = 0;

			dprint(L"Attempting to verify signature %d:\n", i++);
			efi_status = get_authenticode_pe_digest_algorithm(
				sig->CertData,
				sig->Hdr.dwLength - sizeof(sig->Hdr),
				&pe_digest_nid, &pe_digest_size);
			if (EFI_ERROR(efi_status)) {
				dprint(L"Cannot determine PE digest: %r\n",
				       efi_status);
				if (ret_efi_status != EFI_SUCCESS)
					ret_efi_status = efi_status;
				offset = ALIGN_VALUE(offset + sz, 8);
				continue;
			}
			dprint(L"Authenticode PE digest: NID=%d, size=%lu\n",
			       pe_digest_nid, (unsigned long)pe_digest_size);

			efi_status = verify_one_signature(sig, sha_list, pe_digest_nid, pe_digest_size);

			/*
			 * If we didn't get EFI_SECURITY_VIOLATION from
			 * checking the hashes above, then any dbx entries are
			 * for a certificate, not this individual binary.
			 *
			 * So don't clobber successes with security violation
			 * here; that just means it isn't a success.
			 */
			if (ret_efi_status != EFI_SUCCESS)
				ret_efi_status = efi_status;
		} else {
			perror(L"Unsupported certificate type %x\n",
				sig->Hdr.wCertificateType);
		}
		offset = ALIGN_VALUE(offset + sz, 8);
	} while (offset < context->SecDir->Size);

	if (ret_efi_status != EFI_SUCCESS) {
		dprint(L"Binary is not authorized\n");
		PrintErrors();
		ClearErrors();
		crypterr(EFI_SECURITY_VIOLATION);
		ret_efi_status = EFI_SECURITY_VIOLATION;
	}
	drain_openssl_errors();
	return ret_efi_status;
}

/*
 * Check that the binary is permitted to load by SBAT.
 */
static EFI_STATUS
verify_buffer_sbat (char *data, int datasize,
		    PE_COFF_LOADER_IMAGE_CONTEXT *context)
{
	int i;
	EFI_IMAGE_SECTION_HEADER *Section;
	char *SBATBase = NULL;
	size_t SBATSize = 0;

	Section = context->FirstSection;
	for (i = 0; i < context->NumberOfSections; i++, Section++) {
		if ((uint64_t)(uintptr_t)&Section[1]
		    > (uintptr_t)(uintptr_t)data + datasize) {
			perror(L"Section exceeds bounds of image\n");
			return EFI_UNSUPPORTED;
		}

		if (CompareMem(Section->Name, ".sbat\0\0\0", 8) != 0)
			continue;

		if (SBATBase || SBATSize) {
			perror(L"Image has multiple SBAT sections\n");
			return EFI_UNSUPPORTED;
		}

		if (Section->NumberOfRelocations != 0 ||
		    Section->PointerToRelocations != 0) {
			perror(L"SBAT section has relocations\n");
			return EFI_UNSUPPORTED;
		}

		/* The virtual size corresponds to the size of the SBAT
		 * metadata and isn't necessarily a multiple of the file
		 * alignment. The on-disk size is a multiple of the file
		 * alignment and is zero padded. Make sure that the
		 * on-disk size is at least as large as virtual size,
		 * and ignore the section if it isn't. */
		if (Section->SizeOfRawData &&
		    Section->SizeOfRawData >= Section->Misc.VirtualSize) {
			uint64_t boundary;
			SBATBase = ImageAddress(data, datasize,
						Section->PointerToRawData);
			SBATSize = Section->SizeOfRawData;
			dprint(L"sbat section base:0x%lx size:0x%lx\n",
			       SBATBase, SBATSize);
			if (checked_add((uint64_t)(uintptr_t)SBATBase, SBATSize, &boundary) ||
			    (boundary > (uint64_t)(uintptr_t)data + datasize)) {
				perror(L"Section exceeds bounds of image\n");
				return EFI_UNSUPPORTED;
			}
		}
	}

	return verify_sbat_section(SBATBase, SBATSize);
}

/*
 * Check that the signature is valid and matches the binary and that
 * the binary is permitted to load by SBAT.
 */
EFI_STATUS
verify_buffer (char *data, int datasize,
	       PE_COFF_LOADER_IMAGE_CONTEXT *context,
	       SHALIST *sha_list, bool parent_verified)
{
	EFI_STATUS efi_status;

	efi_status = verify_buffer_authenticode(data, datasize, context,
						sha_list, parent_verified);
	if (EFI_ERROR(efi_status))
		return efi_status;

	return verify_buffer_sbat(data, datasize, context);
}

/*
 * Protocol entry point. If secure boot is enabled, verify that the provided
 * buffer is signed with a trusted key.
 */
SYSVAPI EFI_STATUS
shim_verify(void *buffer, UINT32 size)
{
	EFI_STATUS efi_status = EFI_SUCCESS;
	PE_COFF_LOADER_IMAGE_CONTEXT context;
	SHALIST sha_list;
	UINT8 sha1hash[SHA1_DIGEST_SIZE];
	UINT8 sha256hash[SHA256_DIGEST_SIZE];
	UINT8 sha384hash[SHA384_DIGEST_SIZE];
	UINT8 sha512hash[SHA512_DIGEST_SIZE];

	if ((INT32)size < 0)
		return EFI_INVALID_PARAMETER;

	sha_list.sha1hash = sha1hash;
	sha_list.sha256hash = sha256hash;
	sha_list.sha384hash = sha384hash;
	sha_list.sha512hash = sha512hash;

	in_protocol = 1;

	efi_status = read_header(buffer, size, &context, true);
	if (EFI_ERROR(efi_status))
		goto done;

	efi_status = generate_hash(buffer, size, &context,
				   &sha_list);
	if (EFI_ERROR(efi_status))
		goto done;

	/* Measure the binary into the TPM */
#ifdef REQUIRE_TPM
	efi_status =
#endif
	tpm_log_pe((EFI_PHYSICAL_ADDRESS)(UINTN)buffer, size, 0, NULL,
		   sha_list.sha1hash, 4);
#ifdef REQUIRE_TPM
	if (EFI_ERROR(efi_status))
		goto done;
#endif

	if (!secure_mode()) {
		efi_status = EFI_SUCCESS;
		goto done;
	}

	efi_status = verify_buffer(buffer, size,
				   &context, &sha_list, false);
done:
	in_protocol = 0;
	return efi_status;
}

SYSVAPI EFI_STATUS
shim_hash(char *data, int datasize, PE_COFF_LOADER_IMAGE_CONTEXT *context,
          UINT8 *sha256hash, UINT8 *sha1hash)
{
	EFI_STATUS efi_status;
	UINT8 sha384hash[SHA384_DIGEST_SIZE];
	UINT8 sha512hash[SHA512_DIGEST_SIZE];

	SHALIST hashes = {
		.sha1hash = sha1hash,
		.sha256hash = sha256hash,
		.sha384hash = sha384hash,
		.sha512hash = sha512hash,
	};

	if (datasize < 0)
		return EFI_INVALID_PARAMETER;

	in_protocol = 1;
	efi_status = generate_hash(data, datasize, context, &hashes);

	in_protocol = 0;

	return efi_status;
}

SYSVAPI EFI_STATUS
shim_read_header(void *data, unsigned int datasize,
                 PE_COFF_LOADER_IMAGE_CONTEXT *context)
{
	EFI_STATUS efi_status;

	in_protocol = 1;
	efi_status = read_header(data, datasize, context, true);
	in_protocol = 0;

	return efi_status;
}

// vim:fenc=utf-8:tw=75:noet
