# relay.S - relay thunks with return-value logging (same idea as Wine's +relay). LGPL-2.1-or-later, see env.h.
	.text
	.globl _relay_enter
_relay_enter:                  # stack: target, name, return address, arguments...
	pushal
	leal 32(%esp), %eax
	pushl %eax
	call _relay_pre            # logs the call, swaps the return address for _relay_exit
	addl $4, %esp
	popal
	ret $4                     # jump to target, drop name
	.globl _relay_exit
_relay_exit:
	pushl $0                   # slot for the caller's return address
	pushal
	leal 32(%esp), %ecx
	pushl %ecx
	call _relay_post           # logs the return value and restores the return address
	addl $4, %esp
	popal
	ret
