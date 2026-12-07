.section __TEXT,__const

.private_extern _swipterm_modules_start
.globl _swipterm_modules_start
.p2align 3
_swipterm_modules_start:
.incbin "build/modules.cpio"
.private_extern _swipterm_modules_end
.globl _swipterm_modules_end
_swipterm_modules_end:
