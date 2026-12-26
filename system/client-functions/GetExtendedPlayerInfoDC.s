.meta key="GetExtendedPlayerInfo"
.meta name="Get extended player info"
.meta description=""

.versions 1OJ1 1OJ2 1OJ3 1OJ4 1OJF 1OEF 1OPF 2OJ4 2OJ5 2OJF 2OEF 2OPF

entry_ptr:
reloc0:
  .data  start
start:
  sts.l  -[r15], pr
  mov.l  -[r15], r9
  mov.l  -[r15], r10
  mov.l  -[r15], r11

  # outbound_cmd = malloc9(command_size)
  mov.l  r11, [command_size_ptr]
  mov.l  r0, [malloc9_ptr]
  calls  [r0]
  mov    r4, r11
  cmpeq  r0, 0
  bt     malloc9_failed
  mov    r9, r0  # r9 = command data pointer

  # header = 30 00 SS SS
  mov    r0, 0x30
  mov.w  [r9], r0
  mov    r0, r11
  mov.w  [r9 + 2], r0

  # memcpy(outbound_cmd.part1, char_file_part1, sizeof(char_file_part1))
  mov    r4, r9
  add    r4, 4
  mov.l  r5, [char_file_part1_ptr]
  mov.l  r6, [char_file_part1_size_ptr]
  calls  memcpy
  mov.l  r5, [r5]

  # memcpy(outbound_cmd.part2, char_file_part2, sizeof(char_file_part2))
  mov    r4, r9
  mov.l  r0, [char_file_part1_size_ptr]
  add    r4, 4
  add    r4, r0
  mov.l  r5, [char_file_part2_ptr]
  mov.l  r6, [char_file_part2_size_ptr]
  calls  memcpy
  mov.l  r5, [r5]

  # r10 = send ptr, r11 = send bytes remaining (already set earlier)
  mov    r10, r9
send_again:
  # root_protocol->wait_send_drain()
  mov.l  r4, [root_protocol_ptr]
  mov.l  r0, [TProtocol_wait_send_drain_ptr]
  calls  [r0]
  mov.l  r4, [r4]

  # TProtocol_wait_send_drain doesn't return anything on 1OJ1 and 1OJ2, so only check the value on later versions
  .versions 1OJ3 1OJ4 1OJF 1OEF 1OPF 2OJ4 2OJ5 2OJF 2OEF 2OPF
  cmpeq  r0, 0
  bf     drain_failed
  .versions 1OJ1 1OJ2 1OJ3 1OJ4 1OJF 1OEF 1OPF 2OJ4 2OJ5 2OJF 2OEF 2OPF

  # root_protocol->send(send_ptr, min(send_bytes_remaining, 0x5B4))
  mov.l  r4, [root_protocol_ptr]
  mov.l  r4, [r4]
  mov    r5, r10
  mov    r6, r11
  mov.l  r0, [max_send_size_ptr]
  cmpge  r0, r6
  bt     skip_adjust_send_size
  mov    r6, r0
skip_adjust_send_size:
  add    r10, r6  # adjust send_ptr
  mov.l  r0, [r4 + 0x18]
  mov.l  r0, [r0 + 0x2C]
  calls  [r0]
  sub    r11, r6  # adjust send_bytes_remaining

  cmpgt  r11, 0
  bt     send_again

drain_failed:
  # free(outbound_cmd)
  mov.l  r0, [free9_ptr]
  calls  [r0]
  mov    r4, r9
  mov    r0, 0

malloc9_failed:
  mov.l  r11, [r15]+
  mov.l  r10, [r15]+
  mov.l  r9, [r15]+
  lds.l  pr, [r15]+
  rets
  nop

memcpy:
  test   r6, r6
  bt     memcpy_done
  mov.l  r0, [r5]+
  mov.l  [r4], r0
  add    r4, 4
  bs     memcpy
  add    r6, -4
memcpy_done:
  rets
  nop

  .align 4

malloc9_ptr:
  .data  <VERS 0x8C2B4A6E 0x8C2C3A06 0x8C30293A 0x8C30FE02 0x8C30E73E 0x8C31025E 0x8C3101DA 0x8C379C0A 0x8C379C6A 0x8C3772AE 0x8C379C6A 0x8C36CD2A>
free9_ptr:
  .data  <VERS 0x8C2B4B3C 0x8C2C3AD4 0x8C302A08 0x8C30FED0 0x8C30E80C 0x8C31032C 0x8C3102A8 0x8C379CD8 0x8C379D38 0x8C37737C 0x8C379D38 0x8C36CDF8>
root_protocol_ptr:
  .data  <VERS 0x8C3862E8 0x8C39C528 0x8C3DB460 0x8C3E8920 0x8C3EAE20 0x8C3BBD00 0x8C3BBC80 0x8C4294A0 0x8C429500 0x8C422F80 0x8C429500 0x8C418A00>
TProtocol_wait_send_drain_ptr:
  .data  <VERS 0x8C010944 0x8C010948 0x8C0109AC 0x8C0109EC 0x8C010980 0x8C0109EC 0x8C0109EC 0x8C010A1C 0x8C010A1C 0x8C010A1C 0x8C010A1C 0x8C010A1C>
char_file_part1_ptr:
  .data  <VERS 0x8C529800 0x8C4750A0 0x8C4B36C0 0x8C4C1120 0x8C4C3080 0x8C494120 0x8C4940A0 0x8C4EC480 0x8C4EC4E0 0x8C4E5F80 0x8C4EC4E0 0x8C4DB9E0>
char_file_part2_ptr:
  .data  <VERS 0x8C529804 0x8C4750A4 0x8C4B36C4 0x8C4C1124 0x8C4C3084 0x8C494124 0x8C4940A4 0x8C4EC484 0x8C4EC4E4 0x8C4E5F84 0x8C4EC4E4 0x8C4DB9E4>
char_file_part1_size_ptr:
  .label char_file_part1_size, 0x41C  # Same size on all versions, DC NTE through BB
  .data  char_file_part1_size
char_file_part2_size_ptr:
  .label char_file_part2_size, <VERS 0x0694 0x0FB8 0x112C 0x112C 0x112C 0x112C 0x112C 0x12D8 0x12D8 0x12D8 0x12D8 0x12D8>
  .data  char_file_part2_size
command_size_ptr:
  .data  (4 + char_file_part1_size + char_file_part2_size)
max_send_size_ptr:
  .data  0x5B4
