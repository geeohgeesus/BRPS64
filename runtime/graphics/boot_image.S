.section .rodata,"a",@progbits
.balign 16
.globl brps64_boot_image
.hidden brps64_boot_image
.type brps64_boot_image,@object
brps64_boot_image:
.incbin "brps64-background.bgra"
.size brps64_boot_image, .-brps64_boot_image
.section .note.GNU-stack,"",@progbits
