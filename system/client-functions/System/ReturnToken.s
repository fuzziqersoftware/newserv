entry_ptr:
reloc0:
  .data   start

.versions X86
start:
  call    resume
token:
  .data   0
resume:
  pop     eax
  mov     eax, [eax]
  ret

.versions PPC
start:
  mflr    r0
  bl      resume
token:
  .data   0
resume:
  mflr    r3
  mtlr    r0
  lwz     r3, [r3]
  blr

.versions SH4
start:
  mov.l   r0, [token_ptr]
  rets
  nop
  .align  4
token_ptr:
  .data   0
