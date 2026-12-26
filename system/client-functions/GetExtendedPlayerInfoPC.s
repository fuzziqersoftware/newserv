.meta key="GetExtendedPlayerInfo"
.meta name="Get extended player info"
.meta description=""

.versions 2W00 2W23 2W35

.label   allocator_instance, <VERS 0x00613910 0x006FCB00 0x006FACD8>
.label   malloc_with_instance, <VERS 0x0048F660 0x0050F4E0 0x0050EF20>  # [std+4](Allocator* this @ ecx, uint32_t size @ [esp + 4])
.label   free_with_instance, <VERS 0x0048F6F0 0x0050F570 0x0050EFB0>  # [std+4](Allocator* this @ ecx, void* data @ [esp + 4])
.label   char_file_part1, <VERS 0x00627B24 0x0071188C 0x0070FA2C>
.label   char_file_part2, <VERS 0x00627B3C 0x007118A4 0x0070FA44>
.label   char_file_part1_size, 0x041C
.label   char_file_part2_size, 0x1930
.label   TProtocol_wait_send_drain, <VERS 0x0043FBF0 0x0046F6A0 0x0046F780>  # [std](TProtocol* this @ ecx)
.label   root_protocol, <VERS 0x00613800 0x006FC9F0 0x006FABC8>

entry_ptr:
reloc0:
  .data  start
start:
  push   ebx
  push   esi
  push   edi

  # outbound_cmd = malloc9(command_size)
  mov    esi, (4 + char_file_part1_size + char_file_part2_size)
  push   esi
  mov    ecx, [allocator_instance]
  mov    eax, malloc_with_instance
  call   eax
  test   eax, eax
  jz     malloc9_failed
  mov    edi, eax

  # header = SS SS 30 00
  mov    [edi], si
  mov    word [edi + 2], 0x0030

  # memcpy_dwords(outbound_cmd.part1, char_file_part1, sizeof(char_file_part1) / 4)
  lea    edx, [edi + 4]
  mov    eax, [char_file_part1]
  mov    ecx, (char_file_part1_size >> 2)
  call   memcpy_dwords

  # memcpy_dwords(outbound_cmd.part2, char_file_part2, sizeof(char_file_part2) / 4)
  lea    edx, [edi + 4 + char_file_part1_size]
  mov    eax, [char_file_part2]
  mov    ecx, (char_file_part2_size >> 2)
  call   memcpy_dwords

  # r10 = send ptr, esi = send bytes remaining (already set earlier)
  mov    ebx, edi
send_again:
  # root_protocol->wait_send_drain()
  mov    ecx, [root_protocol]
  mov    eax, TProtocol_wait_send_drain
  call   eax
  test   eax, eax
  jnz    drain_failed

  # root_protocol->send(send_ptr, min(send_bytes_remaining, 0x5B4))
  mov    ecx, [root_protocol]
  mov    eax, [ecx]
  mov    eax, [eax + <VERS 0x20 0x24 0x20>]  # Apparently the vtable slot for send() is different on 2W23
  mov    edx, 0x5B4
  cmp    esi, edx
  cmovl  edx, esi
  push   edx
  push   ebx
  add    ebx, edx
  sub    esi, edx
  call   eax  # root_protocol->send[std+8](const void* data @ [esp + 4], uint32_t size @ [esp + 8])
  test   esi, esi
  jnz    send_again

drain_failed:
  # free(outbound_cmd)
  mov    eax, free_with_instance
  mov    ecx, [allocator_instance]
  push   edi
  call   eax

malloc9_failed:
  pop    edi
  pop    esi
  pop    ebx
  ret

memcpy_dwords:  # [std](void* dest @ edx, const void* src @ eax, size_t dword_count @ ecx)
  push   ebx
memcpy_dwords_again:
  dec    ecx
  mov    ebx, [eax + ecx * 4]
  mov    [edx + ecx * 4], ebx
  test   ecx, ecx
  jnz    memcpy_dwords_again
  pop    ebx
  ret
