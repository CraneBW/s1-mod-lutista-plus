/* Linux user-mode ABI only. The embedded archive is freestanding. */
.syntax unified
.thumb
.text
.global _start
.type _start,%function
.thumb_func
_start:
    ldr r0,[sp]
    add r1,sp,#4
    bl main
    movs r7,#1
    svc 0

.global test_write
.type test_write,%function
.thumb_func
test_write:
    push {r7, lr}
    mov r2,r1
    mov r1,r0
    movs r0,#1
    movs r7,#4
    svc 0
    pop {r7,pc}

.global test_exit
.type test_exit,%function
.thumb_func
test_exit:
    movs r7,#1
    svc 0

.section .note.GNU-stack,"",%progbits
