# what a kernel needs besides: port I/O, control and debug registers, descriptor tables, far returns, processor state,
# and the way up from real mode in 16- and 32-bit code
	.text
	outb %al, %dx
	outw %ax, %dx
	outl %eax, %dx
	inb %dx, %al
	inw %dx, %ax
	inl %dx, %eax
	outb %al, $0x80
	inb $0x71, %al
	inl $0x40, %eax
	outb %al, (%dx)
	mov %cr0, %rax
	mov %cr2, %r9
	movq %cr3, %rdi
	mov %cr4, %r15
	mov %cr8, %rax
	mov %rax, %cr0
	movq %r10, %cr3
	mov %rcx, %cr8
	mov %dr7, %rax
	mov %rax, %dr7
	lgdt (%rdi)
	lidt 8(%rsp)
	ltr %ax
	ltr (%rsi)
	str %eax
	str %cx
	sldt %rax
	lldt %r9w
	lretq
	lret
	iretq
	xsetbv
	xgetbv
	stac
	clac
	invd
	fxsave (%rdi)
	fxsave64 (%rdi)
	fxrstor64 64(%r8)
	xsave (%rdi)
	xsave64 (%rdi)
	xrstor64 (%r9)
	xsaveopt64 (%rdi,%rcx,8)
	xsavec (%rsi)
	xsavec64 (%rsi)
	xsaves64 (%rsi)
	xrstors64 (%rsi)
	clflushopt (%rax)
	clwb 64(%r12)
	rdfsbase %rax
	rdgsbase %r9
	wrfsbase %rdi
	wrgsbase %r11
	rdrand %rax
	rdrand %r8d
	rdseed %cx
	ljmpl *(%rax)
	lcall *8(%rdi)
	movl %cs, %ebx
	movw %cs, %ax
	movw %ss, (%rdi)
	movl %eax, %ds
	movq %gs:0, %rax
	pushq %gs:16
	swapgs
begin:
	.code16
	cli
	cld
	movl %cs, %ebx
	shll $4, %ebx
	movw %cs, %ax
	movw %ax, %ds
	movb $1, %al
	movw $0x1234, %cx
	addw $0x1234, %cx
	addl $0x12345678, %ecx
	addl $0x12345678, %eax
	cmpw $0x1234, %ax
	testl $0x100, %eax
	pushl $5
	pushl $0x12345
	push %ax
	push %eax
	pop %ecx
	lgdtl table - begin
	lgdtw table - begin
	movl %cr0, %eax
	orl $1, %eax
	movl %eax, %cr0
	movl (%ebx), %eax
	movw 4(%ebx,%ecx,2), %ax
	movsl
	rep movsw
	lretl
	int $0x10
	outl %eax, %dx
	outw %ax, %dx
	ljmpl *(far - begin)
	ljmpw *(far - begin)
	ljmpl $8, $0x1000
	.code32
	movl $0x10, %eax
	movw %ax, %ss
	movl %eax, %es
	movl %cr4, %eax
	movl %eax, %cr4
	movl (far - begin)(%ebx), %eax
	movw 6(%esi), %cx
	movl %ecx, (table - begin)
	pushl %ebp
	popl %esi
	pushl $0x12345
	rdmsr
	orl $0x80010000, %eax
	call *%edx
	jmp *(%ecx)
	rep stosl
	iretl
	ljmpl *(far - begin)(%ebx)
	ljmp $0x18, $0x123456
	.code64
	movq (far - begin)(%rbx), %rsp
	callq *%rax
	hlt
	.balign 8
table:
	.word 31
	.long 0
far:
	.long 0
	.word 8
