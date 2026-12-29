.section .rodata,"a",@progbits
.balign 16
.globl brps64_boot_image
.hidden brps64_boot_image
.type brps64_boot_image,@object
brps64_boot_image:
.incbin "brps64-background.bgra"
.size brps64_boot_image, .-brps64_boot_image
.balign 16
.globl brps64_language_art
.hidden brps64_language_art
.type brps64_language_art,@object
brps64_language_art:
.incbin "brps64-language.bin"
.size brps64_language_art, .-brps64_language_art
.section .note.GNU-stack,"",@progbits
