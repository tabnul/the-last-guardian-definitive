# Guide (hint box) list layout, 0x1bbbcf0, as tlg_patches.py GUIDE_LIST_NEW writes it: the same code
# as the game's, but its three reads of the layout's x add K (UI canvas width - 1920, written by
# tlg_patches.py) and without the stack canary check. Build: as --64 -o g.o this.S; ld -Ttext=0x1bbbcf0
# -e _start --oformat binary -o g.bin g.o; then pad to 448 bytes with 0xcc (test_tlg_patches checks it).
    .text
    .globl _start
    .set SORT, 0x1bbbeb0
    .set SET,  0x1bc3210
_start:
    push %rbp
    mov %rsp,%rbp
    push %r15
    push %r14
    push %r13
    push %r12
    push %rbx
    sub $0x28,%rsp
    mov %rdi,%r15
    mov 0x80(%r15),%rdi
    mov 0x88(%r15),%edx
    lea (%rdi,%rdx,8),%rsi
    call SORT
    mov 0x18(%r15),%rdi
    test %rdi,%rdi
    je NOHEAD
    mov 0x98(%r15),%rax
    lea -0x38(%rbp),%rsi
    vmovq 0x24(%rax),%xmm0
    vaddss K(%rip),%xmm0,%xmm0
    vmovq %xmm0,-0x38(%rbp)
    call SET
    mov 0x98(%r15),%rax
    vmovss 0x2c(%rax),%xmm0
    vaddss K(%rip),%xmm0,%xmm0
    vmovss %xmm0,-0x40(%rbp)
    vmovss 0x30(%rax),%xmm0
    mov 0x18(%r15),%rcx
    vmovss 0x1f4(%rcx),%xmm1
    vsubss 0x3c(%rax),%xmm1,%xmm1
    vaddss %xmm0,%xmm1,%xmm0
    vmovss %xmm0,-0x3c(%rbp)
    vmovss %xmm0,-0x44(%rbp)
    mov 0x88(%r15),%r13d
    test %r13,%r13
    je END
    mov 0x80(%r15),%r12
    shl $3,%r13
    lea -0x40(%rbp),%r14
L1:
    mov (%r12),%rbx
    cmpl $0,0xc4(%rbx)
    je L1N
    cmpl $7,0x10(%rbx)
    je L1N
    mov %rbx,%rdi
    mov %r14,%rsi
    call SET
    mov 0x98(%r15),%rax
    vmovss -0x44(%rbp),%xmm1
    vmovss 0x5c(%rax),%xmm0
    vaddss 0x1f4(%rbx),%xmm0,%xmm0
    vaddss %xmm1,%xmm0,%xmm1
    vmovss %xmm1,-0x44(%rbp)
    vmovss %xmm1,-0x3c(%rbp)
L1N:
    add $8,%r12
    add $-8,%r13
    jne L1
    jmp END
NOHEAD:
    mov 0x98(%r15),%rax
    vmovss 0x2c(%rax),%xmm0
    vaddss K(%rip),%xmm0,%xmm0
    vmovss %xmm0,-0x40(%rbp)
    mov 0x30(%rax),%eax
    mov %eax,-0x3c(%rbp)
    mov 0x88(%r15),%r12d
    test %r12,%r12
    je END
    mov 0x80(%r15),%rbx
    vmovd %eax,%xmm0
    shl $3,%r12
    lea -0x40(%rbp),%r14
    vmovss %xmm0,-0x44(%rbp)
L2:
    mov (%rbx),%r13
    cmpl $7,0x10(%r13)
    je L2N
    mov %r13,%rdi
    mov %r14,%rsi
    call SET
    mov 0x98(%r15),%rax
    vmovss -0x44(%rbp),%xmm1
    vmovss 0x5c(%rax),%xmm0
    vaddss 0x1f4(%r13),%xmm0,%xmm0
    vaddss %xmm1,%xmm0,%xmm1
    vmovss %xmm1,-0x44(%rbp)
    vmovss %xmm1,-0x3c(%rbp)
L2N:
    add $8,%rbx
    add $-8,%r12
    jne L2
END:
    movb $0,0x9(%r15)
    add $0x28,%rsp
    pop %rbx
    pop %r12
    pop %r13
    pop %r14
    pop %r15
    pop %rbp
    ret
    .p2align 2, 0xcc
K:  .float 0.0
