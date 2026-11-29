/* port_binaries.S -- embed the baked binary blobs that binaries.s provided on
 * the PSX (it used `incbin`). Assembled for x86; the bytes are layout-agnostic,
 * and the 32-bit (-m32) C build interprets them with the correct PSX layout.
 *
 * Paths resolve against the repo root, passed to the assembler via -I. */

/* On i686 PE/COFF (MinGW) C symbols carry a leading underscore; ELF does not. */
#if defined(_WIN32) && !defined(__x86_64__)
# define SYM(n) _##n
#else
# define SYM(n) n
#endif

	.section .data
	.balign 4
	.globl SYM(frogpsx_mwi)
SYM(frogpsx_mwi):
	.incbin "merge/FROGPSX.MWI"
	.balign 4
	.globl SYM(card_image)
SYM(card_image):
	.incbin "binaries/FROGSAVE.TIM"
