.meta visibility="all"
.meta name="Target colors"
.meta description="Changes the target\ncrosshair colors"

# Define the colors here as RGB888. The default values are given in the table in the comment here.
#                                                   --DC--  --PC--  GC-NTE  --GC--  --XB--  --BB--
.label    center_action_color,          0xFF00FF  # FF0000  FF0000  00C700  00C700  00C700  00C700
.label    right_action_color,           0xFFFF00  # FFFF00  FFFF00  808080  B3B3B3  0000FF  0000FF
.label    left_action_color,            0x00FFFF  # 0000FF  0000FF  FF0000  FF0000  FF0000  FF0000
.label    bb_action1_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action2_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action3_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action4_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action5_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action6_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action7_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action8_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action9_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    bb_action0_color,             0x6BCFF5  # ------  ------  ------  ------  ------  6BCFF5
.label    disabled_center_action_color, 0x000000  # 661A1A  661A1A  006300  006300  006300  006300

entry_ptr:
reloc0:
  .data   start
start:
  .include  WriteCodeBlocks

  .versions 1OJ1
  .label    base_addr, 0x8C25AE7C
  .versions 1OJ2
  .label    base_addr, 0x8C26D574
  .versions 1OJ3
  .label    base_addr, 0x8C2A7A1C
  .versions 1OJ4
  .label    base_addr, 0x8C2AB6CC
  .versions 1OJF
  .label    base_addr, 0x8C2B24AC
  .versions 1OEF
  .label    base_addr, 0x8C2ABF4C
  .versions 1OPF
  .label    base_addr, 0x8C2ABA8C
  .versions 2OJ4
  .label    base_addr, 0x8C312DAC
  .versions 2OJ5
  .label    base_addr, 0x8C312DB4
  .versions 2OJF
  .label    base_addr, 0x8C310824
  .versions 2OEF
  .label    base_addr, 0x8C312DA4
  .versions 2OPF
  .label    base_addr, 0x8C307354
  .versions 2W00
  .label    base_addr, 0x005BF230
  .versions 2W23
  .label    base_addr, 0x0069CDC8
  .versions 2W35
  .label    base_addr, 0x0069AFE0
  .versions 3OJT
  .label    base_addr, 0x804CA1DC
  .versions 3OJD
  .label    base_addr, 0x8049465C
  .versions 3OJ2
  .label    base_addr, 0x804A1F14
  .versions 3OJ3
  .label    base_addr, 0x804A5634
  .versions 3OJ4
  .label    base_addr, 0x804A7AD4
  .versions 3OJ5
  .label    base_addr, 0x804A7894
  .versions 3OE0
  .label    base_addr, 0x804A26C4
  .versions 3OE1
  .label    base_addr, 0x804A2BA4
  .versions 3OE2
  .label    base_addr, 0x804A7164
  .versions 3OP0
  .label    base_addr, 0x804A75E4
  .versions 3SJT
  .label    base_addr, 0x80409A44
  .versions 3SE0
  .label    base_addr, 0x804447F4
  .versions 3SJ0
  .label    base_addr, 0x80443BF4
  .versions 3SP0
  .label    base_addr, 0x80446BAC
  .versions 4OJB
  .label    base_addr, 0x0053D788
  .versions 4OJD
  .label    base_addr, 0x0053DE00
  .versions 4OJU
  .label    base_addr, 0x00545320
  .versions 4OED
  .label    base_addr, 0x005427A0
  .versions 4OEU
  .label    base_addr, 0x00542040
  .versions 4OPD
  .label    base_addr, 0x005427A0
  .versions 4OPU
  .label    base_addr, 0x00542B40
  .versions 50YJ
  .label    base_addr, 0x009F35A0
  .versions 59NJ
  .label    base_addr, 0x009FD540
  .versions 59NL
  .label    base_addr, 0x009FF540

  .all_versions
  .data     base_addr
  .data     (data_end - data_start)
data_start:
  .data     encode_float(1)
  .data     encode_float(((center_action_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((center_action_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((center_action_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((center_action_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((center_action_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((center_action_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((right_action_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((right_action_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((right_action_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((left_action_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((left_action_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((left_action_color & 0xFF) / 255.0)
  .versions 50YJ 59NJ 59NL
  .data     encode_float(1)
  .data     encode_float(((bb_action1_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action1_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action1_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action2_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action2_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action2_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action3_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action3_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action3_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action4_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action4_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action4_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action5_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action5_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action5_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action6_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action6_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action6_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action7_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action7_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action7_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action8_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action8_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action8_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action9_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action9_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action9_color & 0xFF) / 255.0)
  .data     encode_float(1)
  .data     encode_float(((bb_action0_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((bb_action0_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((bb_action0_color & 0xFF) / 255.0)
  .all_versions
  .data     encode_float(1)
  .data     encode_float(((disabled_center_action_color >> 16) & 0xFF) / 255.0)
  .data     encode_float(((disabled_center_action_color >> 8) & 0xFF) / 255.0)
  .data     encode_float((disabled_center_action_color & 0xFF) / 255.0)
data_end:

  .data     0x00000000
  .data     0x00000000
