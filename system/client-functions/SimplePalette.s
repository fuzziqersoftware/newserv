# Patch by Blst
.meta visibility="all"
.meta key="SimplePalette"
.meta name="Simple Palette"
.meta description="Require holding\nL and R triggers\nfor Photon Blasts"

.versions 2OJF 2OJ5 2OEF 2OPF

entry_ptr:
reloc0:
  .data   start
start:
 .include WriteCodeBlocks
#TODO: maybe code not in raw bytes, v1 porting

#Patch code call
 .align 4
 .data <VERS 0x8c027076 0x8c026f0e 0x8c026f0e 0x8c026f0e>
 .data 14
 .data 0x400bd002 #mov.l +0x02,r0/jsr @r0 | Move custom code address and call it
 .data 0xa0192008 #_tst r0,r0/bra +0x19 | run replaced original code as delayed instruction/branch to normal code after custom code is ran
 nop
 .data <VERS 0x8c2f8610 0x8c2faba0 0x8c2fab90 0x8c2ef140> #Custom code address
 nop

#Custom code
 .align 4
 .data <VERS 0x8c2f8610 0x8c2faba0 0x8c2fab90 0x8c2ef140>
 .data 48
 .data 0x7d013dda #subc r13,r13/add #0x1,r13 | Original code replacement
 .data 0x890d2dd8 #tst r13,r13/bt (exit) | Original code replacement end
 .data 0x6000d007 #mov.l +0x07,r0/mov.b @r0,r0 | Get trigger press status in r0
 .data 0x8905c802 #tst #0x02,r0/bt +0x05 | Test and branch if L trigger isn't held down to code for not showing photon blasts
 .data 0x8903c801 #tst #0x01,r0/bt +0x03 | Test and branch if R trigger isn't held down to code for not showing photon blasts (required for alternate L/R button config)
 .data 0xe401d005 #mov.l +0x05,r0/mov #0x1,r4 | Move struct thing and flag to show photon blasts to r4
 .data 0x0e46000b #rts/_mov.l r4,@(r0,r14) | Exit code + write flag to struct
 .data 0xe400d003 #mov.l +0x03,r0/mov #0x0,r4 | Move struct thing and flag to not show photon blasts to r4
 .data 0x0e46000b #rts/_mov.l r4,@(r0,r14) | Exit code + write flag to struct
 .data 0x0009000b #rts/nop | regular exit for no pb charge condition
 .data <VERS 0x8c4270c2 0x8c42d6c2 0x8c42d6c2 0x8c41cbc2>
 .data 0x000004e4 #struct thing for photon blast showing

 .align 4
 .data 0x00000000
 .data 0x00000000
