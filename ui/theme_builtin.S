/* SPDX-License-Identifier: GPL-3.0-or-later */
	.section .rodata.diskos_themes,"a",%progbits
	.macro embed_theme name, file
	.globl disktheme_\name, disktheme_\name\()_end
	.type disktheme_\name,%object
disktheme_\name:
	.incbin "\file"
disktheme_\name\()_end:
	.size disktheme_\name, disktheme_\name\()_end - disktheme_\name
	.endm

	embed_theme halo, halo.disktheme
	embed_theme something, something.disktheme
	embed_theme hifi, hifi.disktheme
	embed_theme terminal, terminal.disktheme
	embed_theme bauhaus, bauhaus.disktheme
	embed_theme blueprint, blueprint.disktheme
	embed_theme stone, stone.disktheme
	embed_theme zine, zine.disktheme

	.section .rodata.diskos_theme_starter,"a",%progbits
	embed_theme starter, Starter.disktheme

	.section .note.GNU-stack,"",%progbits
