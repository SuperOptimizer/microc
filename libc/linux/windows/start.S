/* x86-64 Windows: the entry, calls into Windows' DLLs (its own calling convention) and calls from them. */
	.text
	.globl _start
	.type _start, %function
_start:
	xorl %ebp, %ebp
	andq $-16, %rsp
	call __win_start
	hlt
	.size _start, . - _start

/* long __wincall(void *fn, long n, const long *args): fn(args[0 .. n - 1]) as Windows calls: rcx rdx r8 r9, the
   rest above 32 bytes of the callee's own. It keeps every register our convention wants kept. */
	.globl __wincall
	.type __wincall, %function
__wincall:
	pushq %rbp
	movq %rsp, %rbp
	movq %rdi, %rax
	leaq 5(%rsi), %rcx
	andq $-2, %rcx
	shlq $3, %rcx
	subq %rcx, %rsp
	andq $-16, %rsp
	xorl %ecx, %ecx
1:	cmpq %rsi, %rcx
	jge 2f
	movq (%rdx,%rcx,8), %r8
	movq %r8, (%rsp,%rcx,8)
	incq %rcx
	jmp 1b
2:	movq 0(%rsp), %rcx
	movq 8(%rsp), %rdx
	movq 16(%rsp), %r8
	movq 24(%rsp), %r9
	call *%rax
	leave
	ret
	.size __wincall, . - __wincall

/* What Windows calls: its convention has rdi, rsi and xmm6 - xmm15 kept as well. rcx and rdx go on as the first two
   arguments of the C function whose address is in rax. */
	.type callback, %function
callback:
	pushq %rbp
	movq %rsp, %rbp
	pushq %rdi
	pushq %rsi
	andq $-16, %rsp
	subq $160, %rsp
	movups %xmm6, 0(%rsp)
	movups %xmm7, 16(%rsp)
	movups %xmm8, 32(%rsp)
	movups %xmm9, 48(%rsp)
	movups %xmm10, 64(%rsp)
	movups %xmm11, 80(%rsp)
	movups %xmm12, 96(%rsp)
	movups %xmm13, 112(%rsp)
	movups %xmm14, 128(%rsp)
	movups %xmm15, 144(%rsp)
	cld
	movq %rcx, %rdi
	movq %rdx, %rsi
	call *%rax
	movups 0(%rsp), %xmm6
	movups 16(%rsp), %xmm7
	movups 32(%rsp), %xmm8
	movups 48(%rsp), %xmm9
	movups 64(%rsp), %xmm10
	movups 80(%rsp), %xmm11
	movups 96(%rsp), %xmm12
	movups 112(%rsp), %xmm13
	movups 128(%rsp), %xmm14
	movups 144(%rsp), %xmm15
	movq -8(%rbp), %rdi
	movq -16(%rbp), %rsi
	leave
	ret
	.size callback, . - callback

	.globl __win_cb_exception
	.type __win_cb_exception, %function
__win_cb_exception:
	leaq __win_exception(%rip), %rax
	jmp callback
	.globl __win_cb_unhandled
	.type __win_cb_unhandled, %function
__win_cb_unhandled:
	leaq __win_unhandled(%rip), %rax
	jmp callback
	.globl __win_cb_ctrl
	.type __win_cb_ctrl, %function
__win_cb_ctrl:
	leaq __win_ctrl(%rip), %rax
	jmp callback
	.globl __win_cb_timer
	.type __win_cb_timer, %function
__win_cb_timer:
	leaq __win_timer(%rip), %rax
	jmp callback
	.globl __win_cb_child
	.type __win_cb_child, %function
__win_cb_child:
	leaq __win_child(%rip), %rax
	jmp callback
	.globl __win_cb_parent
	.type __win_cb_parent, %function
__win_cb_parent:
	leaq __win_parent(%rip), %rax
	jmp callback
	.globl __win_cb_sigthread
	.type __win_cb_sigthread, %function
__win_cb_sigthread:
	leaq __win_sigthread(%rip), %rax
	jmp callback

/* The start of a thread Windows made, on the small stack it gave: rcx is what __clone passed. It never returns. */
	.globl __win_thread_entry
	.type __win_thread_entry, %function
__win_thread_entry:
	xorl %ebp, %ebp
	movq %rcx, %rdi
	andq $-16, %rsp
	call __win_thread_main
	hlt
	.size __win_thread_entry, . - __win_thread_entry

	.globl __win_set_fs
	.type __win_set_fs, %function
__win_set_fs:
	movq %rdi, %gs:0x1678
	ret
	.size __win_set_fs, . - __win_set_fs
	.globl __win_fs
	.type __win_fs, %function
__win_fs:
	movq %gs:0x1678, %rax
	ret
	.size __win_fs, . - __win_fs

/* void __win_switch(char *hi, char *lo, void (*fn)(void *), void *arg): fn(arg) on the stack [lo, hi), which the
   thread's block names from now on (Windows looks there when it raises an exception), as fibers do. */
	.globl __win_switch
	.type __win_switch, %function
__win_switch:
	movq %rdi, %gs:0x8
	movq %rsi, %gs:0x10
	movq %rdi, %rsp
	andq $-16, %rsp
	xorl %ebp, %ebp
	movq %rcx, %rdi
	call *%rdx
	hlt
	.size __win_switch, . - __win_switch
	.globl __win_set_stack
	.type __win_set_stack, %function
__win_set_stack:
	movq %rdi, %gs:0x8
	movq %rsi, %gs:0x10
	ret
	.size __win_set_stack, . - __win_set_stack
/* void __win_set_zone(char *base, long bytes): where the stack's reservation begins (that of the first is what Windows
   frees at the thread's end), and what is kept back for the handler of its overflow. The old base is returned. */
	.globl __win_set_zone
	.type __win_set_zone, %function
__win_set_zone:
	movq %gs:0x1478, %rax
	movq %rdi, %gs:0x1478
	movl %esi, %gs:0x1748
	ret
	.size __win_set_zone, . - __win_set_zone
	.globl __win_get_stack
	.type __win_get_stack, %function
__win_get_stack:
	movq %gs:0x8, %rax
	movq %rax, 0(%rdi)
	movq %gs:0x10, %rax
	movq %rax, 8(%rdi)
	ret
	.size __win_get_stack, . - __win_get_stack

/* Where a signal's handler starts: rsp is the frame winsig.c laid out (struct frame): the registers of the
   interrupted code first (as in Linux's ucontext, from byte 40), what iretq takes at 1024, the vector registers at 1088. */
	.globl __win_sigentry
	.type __win_sigentry, %function
__win_sigentry:
	cld
	movq %rsp, %rbx
	movl $-1, %eax
	movl $-1, %edx
	.byte 0x48, 0x0f, 0xae, 0xa3, 0x40, 0x04, 0x00, 0x00 /* xsave64 1088(%rbx) */
	movq %rbx, %rdi
	subq $64, %rsp
	call __win_sigrun
	movl $-1, %eax
	movl $-1, %edx
	.byte 0x48, 0x0f, 0xae, 0xab, 0x40, 0x04, 0x00, 0x00 /* xrstor64 1088(%rbx) */
	movq 40(%rbx), %r8
	movq 48(%rbx), %r9
	movq 56(%rbx), %r10
	movq 64(%rbx), %r11
	movq 72(%rbx), %r12
	movq 80(%rbx), %r13
	movq 88(%rbx), %r14
	movq 96(%rbx), %r15
	movq 104(%rbx), %rdi
	movq 112(%rbx), %rsi
	movq 120(%rbx), %rbp
	movq 136(%rbx), %rdx
	movq 144(%rbx), %rax
	movq 152(%rbx), %rcx
	leaq 1024(%rbx), %rsp
	movq 128(%rbx), %rbx
	iretq
	.size __win_sigentry, . - __win_sigentry
