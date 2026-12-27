# Inspired by and adapted from the original patch for Ep1&2 made by Ralf @ GC-Forever and Aleron Ives
# https://www.gc-forever.com/forums/viewtopic.php?t=2050
# https://www.gc-forever.com/forums/viewtopic.php?t=2049
# Dreamcast port by Blst

.meta visibility="all"
.meta key="RareDropNotifications"
.meta name="Rare alerts"
.meta description="Show rare items on\nthe map and play a\nsound when a rare\nitem drops"

.versions 2OJF 2OJ5 2OEF 2OPF

.label   is_item_rare, <VERS 0x8C02E14C 0x8C02DF90 0x8C02DF90 0x8C02DF90>
.label   on_drop_hook_addr, <VERS 0x8C02DD1C 0x8C02DB60 0x8C02DB60 0x8C02DB60>
.label   minimap_render_hook_addr, <VERS 0x8C02E19C 0x8C02DFD8 0x8C02DFD8 0x8C02DFD8>

entry_ptr:
reloc0:
  .data   start
start:
  .include  WriteCodeBlocks

  # Replace function call from command 6x5F to call to custom code for sound
  .align    4
  .data     <VERS 0x8C1944E4 0x8C195478 0x8C195478 0x8C194F10>
  .data     4
  .data     on_drop_hook_addr

  # Replace function call from TItem::update in the case when the item is on the ground
  .align    4
  .data     <VERS 0x8C0734A0 0x8C0739B0 0x8C0739B0 0x8C073654>
  .data     4
  .data     minimap_render_hook_addr

  # Custom code that goes to check if item is rare and in the area the player is in and plays sound if it is
  .align    4
  .data     on_drop_hook_addr
  .data     assert_eq(play_sound_hook_end - play_sound_hook_start, 0x48)
play_sound_hook_start:
  mov.l     r0, [get_item_floor_ptr]
  calls     [r0]
  mov       r5, 0x0
  mov.b     r7, [r14]
  mov.l     r0, [current_floor_ptr]
  mov.b     r0, [r0]
  cmpeq     r7, r0
  bf        play_sound_hook_skip_sound
  mov.l     r0, [is_item_rare_ptr1]
  mov       r5, r14
  add       r5, 0x10
  calls     [r0]
  mov.l     r5, [r5]
  cmpeq     r0, 0x0
  bt        play_sound_hook_skip_sound
  mov.l     r4, [sound_id_ptr]
  mov       r7, 0x0
  mov.l     r0, [play_sound_ptr]
  mov       r6, r7
  calls     [r0]
  mov       r5, r7
play_sound_hook_skip_sound:
  add       r15, 0x10
  lds       pr, [r15]+
  rets
  mov.l     r14, [r15]+
  nop
get_item_floor_ptr:
  .data     <VERS 0x8C1629BC 0x8C1631C8 0x8C1631C8 0x8C162DE4>
current_floor_ptr:
  .data     <VERS 0x8C456324 0x8C45C904 0x8C45C904 0x8C44BE04>
is_item_rare_ptr1:
  .data     is_item_rare
sound_id_ptr:
  .data     0x00050013
play_sound_ptr:
  .data     <VERS 0x8C05FA44 0x8C05FF54 0x8C05FF54 0x8C05FBF8>
play_sound_hook_end:

  # Custom code for checking if an item is rare or not (from r5)
  .align    4
  .data     is_item_rare
  .data     assert_eq(is_item_rare_end - is_item_rare_start, 0x44)
is_item_rare_start:
  extu.b  r0, r5
  cmpeq   r0, 0x0
  bf      is_item_rare_not_weapon
  shr     r5, 8
  extu.b  r0, r5
  mov     r6, 0xC
  cmpa    r0, r6
  bt      is_item_rare_return_true
  rets
  mov     r0, 0
is_item_rare_not_weapon:
  cmpeq   r0, 0x1
  bf      is_item_rare_not_armor
  shr     r5, 8
  extu.b  r0, r5
  cmpeq   r0, 0x3
  bt      is_item_rare_is_unit
  shr     r5, 8
  extu.b  r0, r5
  mov     r6, 0x16
  cmpa    r0, r6
  bt      is_item_rare_return_true
is_item_rare_is_unit:
  rets
  mov     r0, 0
is_item_rare_not_armor:
  cmpeq   r0, 0x3
  bf      is_item_rare_return_false
  shr     r5, 8
  extu.b  r0, r5
  mov     r6, 0xB
  cmpa    r0, r6
  bt      is_item_rare_return_true
is_item_rare_return_false:
  rets
  mov     r0, 0
is_item_rare_return_true:
  rets
  mov     r0, 1
is_item_rare_end:

  # Custom code for checking if item is rare, then showing a dot on the map with color FF0000 if it is
  .align    4
  .data     minimap_render_hook_addr
  .data     assert_eq(render_dot_hook_end - render_dot_hook_start, 0x58)
render_dot_hook_start:
  mov     r6, r14
  add     r6, 0x7F
  add     r6, 0x7F
  add     r6, 0x3C
  mov.b   r5, [r6]
  mov     r7, 2
  sub     r6, r7
  shl     r5, 8
  mov.b   r0, [r6]
  or      r5, r0
  sub     r6, r7
  shl     r5, 8
  mov.b   r0, [r6]
  or      r5, r0
  sub     r6, r7
  shl     r5, 8
  mov.b   r7, [r6]
  mov.l   r0, [is_item_rare_ptr2]
  calls   [r0]
  or      r5, r7
  cmpeq   r0, 0x0
  bt      skip_render_dot
  mov     r4, r14
  mov.l   r0, [minimap_render_dot_ptr]
  mov.l   r5, [dot_color_ptr]
  add     r4, 0x3C
  mov     r7, 0x0
  calls   [r0]
  mov     r6, 0x1
skip_render_dot:
  mov     r4, r14
  mov.l   r0, [original_call_ptr]
  calls   [r0]
  nop
  lds     pr, [r15]+
  rets
  mov.l   r14, [r15]+
is_item_rare_ptr2:
  .data     is_item_rare
minimap_render_dot_ptr:
  .data     <VERS 0x8C1028F8 0x8C103098 0x8C103098 0x8C102CD0>
dot_color_ptr:
  .data     0xFFFF0000
original_call_ptr:
  .data     <VERS 0x8C073688 0x8C073B98 0x8C073B98 0x8C07383C>
render_dot_hook_end:

  .align    4
  .data     0x00000000
  .data     0x00000000
