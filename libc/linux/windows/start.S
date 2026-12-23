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

/* The start of a thread Windows made: rcx is what __clone gave it. It never returns. */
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
