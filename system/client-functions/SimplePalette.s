# Patch by Blst
.meta visibility="all"
.meta key="SimplePalette"
.meta name="Simple Palette"
.meta description="Require holding\nL and R triggers\nfor Photon Blasts"

.versions 2OJF 2OJ5 2OEF 2OPF

entry_ptr:
reloc0:
  .data     start
start:
  .include  WriteCodeBlocks

  .label    hook_addr, <VERS 0x8C2F8610 0x8C2FABA0 0x8C2FAB90 0x8C2EF140>

  # Patch code call
  .align    4
  .data     <VERS 0x8C027074 0x8C026F0C 0x8C026F0C 0x8C026F0C>
  .data     assert_eq(patch_call_end - patch_call_start, 0x10)
patch_call_start:
  and       r0, 1
  mov.l     r0, [hook_addr_ptr]
  calls     [r0]
  test      r0, r0  # Replaced original opcode
  bs        +0x36
  nop
hook_addr_ptr:
  .data     hook_addr
patch_call_end:

  # Patch implementation
  .align    4
  .data     hook_addr
  .data     assert_eq(hook_end - hook_start, 0x30)
hook_start:
  # Original code replacement
  subc      r13, r13
  add       r13, 0x1
  test      r13, r13
  bt        skip_pb_palette_update

  # Get trigger press status in r0 and branch if either L or R trigger isn't held down to code for not showing photon
  # blasts (checking both is required for alternate L/R button config)
  mov.l     r0, [trigger_ptr]
  mov.b     r0, [r0]
  test      r0, 0x2
  bt        hide_pb_palette
  test      r0, 0x1
  bt        hide_pb_palette

  # Set flag to show photon blasts and return
  mov.l     r0, [struct_field_offset_ptr]
  mov       r4, 0x1
  rets
  mov.l     [r14 + r0], r4

hide_pb_palette:
  # Set flag to not show photon blasts to r4 and return
  mov.l     r0, [struct_field_offset_ptr]
  mov       r4, 0x0
  rets
  mov.l     [r14 + r0], r4

skip_pb_palette_update:
  rets
  nop

trigger_ptr:
  .data     <VERS 0x8C4270C2 0x8C42D6C2 0x8C42D6C2 0x8C41CBC2>
struct_field_offset_ptr:
  .data     0x000004E4
hook_end:

  .align 4
  .data 0x00000000
  .data 0x00000000
