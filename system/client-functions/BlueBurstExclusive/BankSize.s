# This patch changes the amount of items and Meseta that can be stored in the bank. If the bank item limit is increased
# beyond 200, this patch requires server support for extended bank data stored outside of the player's data. newserv
# has support for this, but you must set the BBMaxBankItems and BBMaxBankMeseta values in config.json to match the
# values used here.

# As written, this changes the meseta limit to 2000000000 and the item limit to 1000. The meseta limit can be any value
# up to 2147483647, and the item limit can be any value up to 1321. To use different values than the defaults, replace
# the values in the .label directives below.

.meta name="More bank slots"
.meta description=""

.versions 50YJ 59NJ 59NL

.label     item_limit, 1000
.label     meseta_limit, 2000000000

entry_ptr:
reloc0:
  .data   start

start:
  .include WriteCodeBlocks

  .data    <VERS 0x006C2AAF 0x006C8C53 0x006C8C0F>
  .data    4
  .data    item_limit
  .data    <VERS 0x006C2B0D 0x006C8C91 0x006C8C4D>
  .data    4
  .data    item_limit
  .data    <VERS 0x006C2A02 0x006C8B98 0x006C8B54>
  .data    4
  .data    (item_limit - 1)
  .data    <VERS 0x006C2A42 0x006C8BD8 0x006C8B94>
  .data    4
  .data    (item_limit * 0x18)
  .data    <VERS 0x006C2BA2 0x006C8D5A 0x006C8D16>
  .data    4
  .data    (item_limit - 1)
  .data    <VERS 0x006C2D02 0x006C8EA2 0x006C8E5E>
  .data    4
  .data    (item_limit - 1)
  .data    <VERS 0x006C2DD0 0x006C8F70 0x006C8F2C>
  .data    4
  .data    (item_limit - 1)
  .data    <VERS 0x006C2EBA 0x006C905A 0x006C9016>
  .data    4
  .data    ((item_limit * 0x18) - 0x10)
  .data    <VERS 0x006C2ED8 0x006C9078 0x006C9034>
  .data    4
  .data    (item_limit * 0x18)
  .data    <VERS 0x006C2FB1 0x006C9151 0x006C910D>
  .data    4
  .data    ((item_limit * 0x18) - 0x10)
  .data    <VERS 0x006C2FCD 0x006C916D 0x006C9129>
  .data    4
  .data    ((item_limit * 0x18) + 8)
  .data    <VERS 0x006C30DA 0x006C927A 0x006C9236>
  .data    4
  .data    item_limit
  .data    <VERS 0x006C30F0 0x006C9290 0x006C924C>
  .data    4
  .data    (item_limit - 1)
  .data    <VERS 0x006C312A 0x006C92CA 0x006C9286>
  .data    4
  .data    (item_limit - 1)
  .data    <VERS 0x006C319E 0x006C933E 0x006C92FA>
  .data    4
  .data    item_limit
  .data    <VERS 0x006C3727 0x006C98C7 0x006C9883>
  .data    4
  .data    item_limit
  .data    <VERS 0x006C38C6 0x006C9A66 0x006C9A22>
  .data    4
  .data    meseta_limit
  .data    <VERS 0x006C417F 0x006CA31F 0x006CA2DB>
  .data    4
  .data    ((item_limit * 0x18) + 8)
  .data    <VERS 0x006C41A7 0x006CA347 0x006CA303>
  .data    4
  .data    item_limit
  .data    <VERS 0x006C4223 0x006CA3C3 0x006CA37F>
  .data    4
  .data    ((item_limit * 0x18) + 8)
  .data    <VERS 0x006D1BD8 0x006D7DC4 0x006D7DAC>
  .data    4
  .data    item_limit
  .data    <VERS 0x006D1BE9 0x006D7DD5 0x006D7DBD>
  .data    4
  .data    item_limit
  .data    <VERS 0x006D1C40 0x006D7E2C 0x006D7E14>
  .data    4
  .data    item_limit
  .data    <VERS 0x006D1A21 0x006D7C0D 0x006D7BF5>
  .data    4
  .data    item_limit

  .data    <VERS 0x006C2C63 0x006C8E03 0x006C8DBF>
  .data    2
  jmp      +0x27

  .data    0
  .data    0
