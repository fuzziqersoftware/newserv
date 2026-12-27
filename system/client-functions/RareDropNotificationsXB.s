# Original code by Ralf @ GC-Forever and Aleron Ives
# https://www.gc-forever.com/forums/viewtopic.php?t=2050
# https://www.gc-forever.com/forums/viewtopic.php?t=2049
# Xbox port by fuzziqersoftware

.meta visibility="all"
.meta key="RareDropNotifications"
.meta name="Rare alerts"
.meta description="Shows rare items on\nthe map and plays a\nsound when a rare\nitem drops"

.versions 4OJB 4OJD 4OJU 4OED 4OEU 4OPD 4OPU

entry_ptr:
reloc0:
  .data     start
start:
  .include  WriteCodeBlocks



  # Map dot render hook

  .label    dot1, <VERS 0x00172220 0x00172310 0x001723F0 0x00172350 0x00172360 0x00172370 0x00172320>
  .data     dot1
  .data     assert_le(dot1_end - dot1_start, 0x10)
  .address  dot1
dot1_start:
  cmp       byte [esi + 0x000000EF], 0x4
  jne       skip_dot
  jmp       dot2_start
dot1_end:

  .label    dot2, <VERS 0x00172245 0x00172335 0x00172415 0x00172375 0x00172385 0x00172395 0x00172345>
  .data     dot2
  .data     assert_le(dot2_end - dot2_start, 0x0B)
  .address  dot2
dot2_start:
  push      0
  push      1
  push      -1  # White
  jmp       dot3_start
dot2_end:

  .label    dot3, <VERS 0x001724A2 0x00172592 0x00172672 0x001725D2 0x001725E2 0x001725F2 0x001725A2>
  .data     dot3
  .data     assert_le(dot3_end - dot3_start, 0x0E)
  .address  dot3
dot3_start:
  lea       edx, [esi + 0x38]
  call      <VERS 0x002DEF40 0x002DFAC0 0x002E1350 0x002E0EA0 0x002E1370 0x002E0ED0 0x002E13A0>  # minimap_render_dot
  add       esp, 0xC
skip_dot:
  mov       eax, esi
  pop       esi
  # Falls through to the original tail-call-optimized target
dot3_end:



  # Notification sound hook

  .label    sound1, <VERS 0x00188388 0x00188548 0x00188648 0x00188538 0x00188578 0x00188558 0x00188538>
  .data     sound1
  .data     assert_le(sound1_end - sound1_start, 0x18)
  .address  sound1
sound1_start:
  pop       edi  # From original function; shorter replacement for add esp, 4
  pop       edi  # From original function
  pop       esi  # From original function
  add       esp, 0xC  # From original function
  test      eax, eax
  je        fail  # Item does not exist (was on a different floor)
  cmp       byte [eax + 0xEF], 0x4
  je        sound2
fail:
  ret
sound1_end:

  .label    sound2, <VERS 0x001888A2 0x00188A62 0x00188B62 0x00188A52 0x00188A92 0x00188A72 0x00188A52>
  .data     sound2
  .data     assert_le(sound2_end - sound2_start, 0x0E)
  .address  sound2
sound2_start:
  xor       ecx, ecx
  push      ecx
  push      ecx
  push      ecx
  push      0x0000055E
  jmp       sound3
sound2_end:

  .label    play_sound, <VERS 0x002E9230 0x002E9DB0 0x002EB390 0x002EB190 0x002EB3B0 0x002EB1C0 0x002EB3E0>
  .label    sound3, <VERS 0x001888E1 0x00188AA1 0x00188BA1 0x00188A91 0x00188AD1 0x00188AB1 0x00188A91>
  .data     sound3
  .data     assert_le(sound3_end - sound3_start, 0x0F)
  .address  sound3
sound3_start:
  call      play_sound  # play_sound(0x55E, nullptr, 0, 0);
  add       esp, 0x10
  ret
sound3_end:

  .data     0x00000000
  .data     0x00000000
