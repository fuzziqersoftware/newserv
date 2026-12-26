.meta key="SetExtendedPlayerInfo"
.meta name="Set extended player info"
.meta description=""

.versions 1OJ1 1OJ2 1OJ3 1OJ4 1OJF 1OEF 1OPF 2OJ4 2OJ5 2OJF 2OEF 2OPF

entry_ptr:
reloc0:
  .data   start
start:
  sts.l   -[r15], pr

  # memcpy(char_file_part1, inbound_part1, sizeof(char_file_part1))
  mov.l   r4, [char_file_part1_ptr]
  mova    r0, [data_ptr]
  mov     r5, r0
  mov.l   r6, [char_file_part1_size_ptr]
  calls   memcpy
  mov.l   r4, [r4]

  # First, copy some important fields from the existing part2 into the new part2 so that the game won't consider the
  # character corrupt after the new part2 is copied over
  mov.l   r1, [char_file_part2_ptr]
  mov.l   r1, [r1]
  mova    r0, [data_ptr]
  mov.l   r2, [char_file_part1_size_ptr]
  add     r2, r0
  # NTE and 11/2000: masked_creation_timestamp; all other versions: save_count
  mov.l   r0, [r1 + <VERS 0x00 0x00 0x14 0x14 0x14 0x14 0x14 0x14 0x14 0x14 0x14 0x14>]
  mov.l   [r2 + <VERS 0x00 0x00 0x14 0x14 0x14 0x14 0x14 0x14 0x14 0x14 0x14 0x14>], r0
  # creation_timestamp
  mov.l   r0, [r1 + 0x04]
  mov.l   [r2 + 0x04], r0
  # signature
  mov.l   r0, [r1 + 0x08]
  mov.l   [r2 + 0x08], r0
  # ppp_username and ppp_password
  mov     r4, r2
  mov     r5, r1
  add     r4, 0x18
  add     r5, 0x18
  calls   memcpy
  mov     r6, 0x2C
  # v1_serial_number and v1_access_key
  mov.l   r0, [v1_creds_offset_ptr]
  mov     r4, r2
  mov     r5, r1
  add     r4, r0
  add     r5, r0
  calls   memcpy
  mov     r6, 0x20
  .versions 2OJ4 2OJ5 2OJF 2OEF 2OPF
  # v2_serial_number and v2_access_key
  mov.l   r0, [v2_creds_offset_ptr]
  mov     r4, r2
  mov     r5, r1
  add     r4, r0
  add     r5, r0
  calls   memcpy
  mov     r6, 0x20
  .versions 1OJ1 1OJ2 1OJ3 1OJ4 1OJF 1OEF 1OPF 2OJ4 2OJ5 2OJF 2OEF 2OPF

  # memcpy(char_file_part2, inbound_part2, sizeof(char_file_part2))
  mov     r4, r1
  mov.l   r6, [char_file_part2_size_ptr]
  calls   memcpy
  mov     r5, r2

  lds.l   pr, [r15]+
  rets
  mov     r0, 0

memcpy:
  test    r6, r6
  bt      memcpy_done
  mov.l   r0, [r5]+
  mov.l   [r4], r0
  add     r4, 4
  bs      memcpy
  add     r6, -4
memcpy_done:
  rets
  nop

  .align  4
v1_creds_offset_ptr:
  .data   <VERS 0x0674 0x0F98 0x110C 0x110C 0x110C 0x110C 0x110C 0x118C 0x118C 0x118C 0x118C 0x118C>
.versions 2OJ4 2OJ5 2OJF 2OEF 2OPF
v2_creds_offset_ptr:
  .data   <VERS 0x12B8 0x12B8 0x12B8 0x12B8 0x12B8>
.versions 1OJ1 1OJ2 1OJ3 1OJ4 1OJF 1OEF 1OPF 2OJ4 2OJ5 2OJF 2OEF 2OPF
char_file_part1_ptr:
  .data   <VERS 0x8C529800 0x8C4750A0 0x8C4B36C0 0x8C4C1120 0x8C4C3080 0x8C494120 0x8C4940A0 0x8C4EC480 0x8C4EC4E0 0x8C4E5F80 0x8C4EC4E0 0x8C4DB9E0>
char_file_part2_ptr:
  .data   <VERS 0x8C529804 0x8C4750A4 0x8C4B36C4 0x8C4C1124 0x8C4C3084 0x8C494124 0x8C4940A4 0x8C4EC484 0x8C4EC4E4 0x8C4E5F84 0x8C4EC4E4 0x8C4DB9E4>
char_file_part1_size_ptr:
  .label  char_file_part1_size, 0x41C  # Same size on all versions, DC NTE through BB
  .data   char_file_part1_size
char_file_part2_size_ptr:
  .label  char_file_part2_size, <VERS 0x0694 0x0FB8 0x112C 0x112C 0x112C 0x112C 0x112C 0x12D8 0x12D8 0x12D8 0x12D8 0x12D8>
  .data   char_file_part2_size
data_ptr:
  # Server adds the character file data here
