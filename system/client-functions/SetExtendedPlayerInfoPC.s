.meta key="SetExtendedPlayerInfo"
.meta name="Set extended player info"
.meta description=""

.versions 2W00 2W23 2W35

.label    char_file_part1, <VERS 0x00627B24 0x0071188C 0x0070FA2C>
.label    char_file_part2, <VERS 0x00627B3C 0x007118A4 0x0070FA44>
.label    char_file_part1_size, 0x041C
.label    char_file_part2_size, 0x1930

entry_ptr:
reloc0:
  .data   start
start:
  jmp     get_data_ptr
get_data_ptr_ret:
  xchg    [esp], esi  # push esi; esi = inbound char file ptr
  push    edi
  mov     edi, [char_file_part1]

  # memcpy(char_file_part1, inbound_part1, sizeof(char_file_part1))
  mov     edx, edi
  mov     eax, esi
  mov     ecx, (char_file_part1_size >> 2)
  call    memcpy_dwords

  # Save values of some fields (by copying them from the existing part2 into the inbound part2) so the game won't
  # consider the character corrupt after updating it
  add     esi, char_file_part1_size  # esi = inbound part2
  mov     edi, [char_file_part2]
  # creation_timestamp
  mov     ecx, [edi + 0x04]
  mov     [esi + 0x04], ecx
  # signature
  mov     ecx, [edi + 0x08]
  mov     [esi + 0x08], ecx
  # save_count, ppp_username, and ppp_password
  lea     edx, [esi + 0x14]
  lea     eax, [edi + 0x14]
  mov     ecx, (0x30 >> 2)
  call    memcpy_dwords
  # serial_number and access_key
  lea     edx, [esi + 0x1910]
  lea     eax, [edi + 0x1910]
  mov     ecx, (0x20 >> 2)
  call    memcpy_dwords

  # memcpy(char_file_part2, inbound_part2, sizeof(char_file_part2))
  mov     edx, edi
  pop     edi
  mov     eax, esi
  pop     esi
  mov     ecx, (char_file_part2_size >> 2)
  # jmp memcpy_dwords (tail call optimization)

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

get_data_ptr:
  call    get_data_ptr_ret
data_ptr:
  # Server adds the character file data here
