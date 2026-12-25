/* SPDX-License-Identifier: LGPL-3.0-or-later */

/*
 * The fonts AuxiliaryOS embeds with freetype_fallback_fonts.S, whose ARM
 * assembler syntax the host assembler rejects.  Same symbols, same bytes.
 */

#ifndef PREVIEW_FONT_DIR
#error PREVIEW_FONT_DIR must name user/gui/fonts
#endif

#define EMBED(symbol,file) \
	__asm__( \
		".section .rodata,\"a\",@progbits\n" \
		".balign 16\n" \
		".global " #symbol "\n" #symbol ":\n" \
		".incbin \"" PREVIEW_FONT_DIR "/" file "\"\n" \
		".global " #symbol "_end\n" #symbol "_end:\n" \
		".byte 0\n" \
		".text\n")

EMBED(aux_lv_font_cjk_ttf,"aux_cjk_ui.ttf");
EMBED(aux_lv_font_icons_ttf,"aux_lvgl_icons.ttf");
