// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * test-pe-reloc.c - attempt to test relocate_coff()
 * Copyright Peter Jones <pjones@redhat.com>
 */

#ifndef SHIM_UNIT_TEST
#define SHIM_UNIT_TEST
#endif
#include "shim.h"

static int
test_image_address(void)
{
	char image[4];
	void *ret;

	assert_equal_return(ImageAddress(image, sizeof(image), 0), &image[0], -1, "got %p expected %p\n");
	assert_equal_return(ImageAddress(image, sizeof(image), 4), NULL, -1, "got %p expected %p\n");
	assert_equal_return(ImageAddress((void *)1, 2, 3), NULL, -1, "got %p expected %p\n");
	assert_equal_return(ImageAddress((void *)-1ull, UINT64_MAX, UINT64_MAX), NULL, -1, "got %p expected %p\n");
	assert_equal_return(ImageAddress((void *)0, UINT64_MAX, UINT64_MAX), NULL, -1, "got %p expected %p\n");
	assert_equal_return(ImageAddress((void *)1, UINT64_MAX, UINT64_MAX), NULL, -1, "got %p expected %p\n");
	assert_equal_return(ImageAddress((void *)2, UINT64_MAX, UINT64_MAX), NULL, -1, "got %p expected %p\n");
	assert_equal_return(ImageAddress((void *)3, UINT64_MAX, UINT64_MAX), NULL, -1, "got %p expected %p\n");

	return 0;
}

/*
 * The LoongArch64 MARK_LA relocation rewrites the same four instructions it
 * uses to represent a 64-bit address:
 *
 *   lu12i.w $rd, imm20   : bits 24..5  hold address bits 31..12
 *   ori     $rd, $rd, imm12 : bits 21..10 hold address bits 11..0
 *   lu32i.d $rd, imm20   : bits 24..5  hold address bits 51..32
 *   lu52i.d $rd, $rd, imm12 : bits 21..10 hold address bits 63..52
 *
 * encode_mark_la() writes @value into @insn the same way the relocation
 * handler reads it back, leaving the opcode/register bits untouched.
 */
#define LA_IMM20_MASK 0x1ffffe0u
#define LA_IMM12_MASK 0x3ffc00u

static void
encode_mark_la(UINT32 *insn, UINT64 value)
{
	insn[0] = (insn[0] & ~LA_IMM20_MASK) |
		  ((UINT32)((value >> 12) & 0xfffff) << 5);
	insn[1] = (insn[1] & ~LA_IMM12_MASK) |
		  ((UINT32)(value & 0xfff) << 10);
	insn[2] = (insn[2] & ~LA_IMM20_MASK) |
		  ((UINT32)((value >> 32) & 0xfffff) << 5);
	insn[3] = (insn[3] & ~LA_IMM12_MASK) |
		  ((UINT32)((value >> 52) & 0xfff) << 10);
}

static int
test_relocate_mark_la(void)
{
	const UINT32 image_size = 0x1000;
	const UINT32 reloc_off = 0x80;
	const UINT32 fixup_rva = 0x100;
	const UINT64 adjust = 0x1000;
	const UINT64 initial = 0x123456789abcdef0ULL;
	UINT32 base_insns[4] = {
		0x14000001,	/* lu12i.w $r1, imm20 */
		0x03800084,	/* ori     $r4, $r4, imm12 */
		0x16000001,	/* lu32i.d $r1, imm20 */
		0x03000084,	/* lu52i.d $r4, $r4, imm12 */
	};
	UINT32 expected[4];
	EFI_IMAGE_BASE_RELOCATION *reloc;
	EFI_IMAGE_DATA_DIRECTORY reloc_dir = { 0 };
	EFI_IMAGE_SECTION_HEADER section = { 0 };
	PE_COFF_LOADER_IMAGE_CONTEXT context = { 0 };
	EFI_STATUS status;
	UINT8 *orig = NULL;
	UINT8 *data = NULL;
	unsigned int i;
	int rc = -1;

	orig = malloc(image_size);
	data = malloc(image_size);
	if (!orig || !data)
		goto out;

	memset(orig, 0, image_size);
	memset(data, 0, image_size);

	reloc = (EFI_IMAGE_BASE_RELOCATION *)(orig + reloc_off);
	reloc->VirtualAddress = fixup_rva;
	reloc->SizeOfBlock = sizeof(*reloc) + sizeof(UINT16);
	((UINT16 *)(reloc + 1))[0] =
		(EFI_IMAGE_REL_BASED_LOONGARCH64_MARK_LA << 12) | 0;

	memcpy(data + fixup_rva, base_insns, sizeof(base_insns));
	encode_mark_la((UINT32 *)(data + fixup_rva), initial);

	reloc_dir.Size = reloc->SizeOfBlock;
	section.PointerToRawData = reloc_off;

	context.ImageSize = image_size;
	context.RelocDir = &reloc_dir;
	context.ImageAddress = (UINT64)(UINTN)data - adjust;

	status = relocate_coff(&context, &section, orig, data);
	assert_goto(status == EFI_SUCCESS, out,
		    "relocate_coff failed: 0x%lx\n", (unsigned long)status);

	memcpy(expected, base_insns, sizeof(expected));
	encode_mark_la(expected, initial + adjust);

	for (i = 0; i < 4; i++) {
		UINT32 got = ((UINT32 *)(data + fixup_rva))[i];

		assert_equal_goto(got, expected[i], out,
				  "got 0x%08x expected 0x%08x (insn %u)\n", i);
	}

	rc = 0;

out:
	free(orig);
	free(data);
	return rc;
}

int
main(void)
{
	int status = 0;
	test(test_image_address);
	test(test_relocate_mark_la);

	return status;
}

// vim:fenc=utf-8:tw=75:noet
