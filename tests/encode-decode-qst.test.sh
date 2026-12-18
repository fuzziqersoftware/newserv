#!/bin/sh

set -e

EXECUTABLE="$1"
if [ -z "$EXECUTABLE" ]; then
  EXECUTABLE="./newserv"
fi

echo "... encode online qst from system/quests/retrieval/q059-gc-e.bin"
$EXECUTABLE encode-qst --gc-v3 --language=E --bin=system/quests/retrieval/q059-gc-e.bin --dat=system/quests/retrieval/q059-gc.dat tests/qst-encoding/q059-gc-e-test.qst
echo "... check encoded online qst"
bindiff tests/qst-encoding/q059-gc-e-online-expected.qst tests/qst-encoding/q059-gc-e-test.qst

echo "... decode online qst"
$EXECUTABLE decode-qst --gc-v3 tests/qst-encoding/q059-gc-e-test.qst
echo "... check decoded bin file"
bindiff system/quests/retrieval/q059-gc-e.bin tests/qst-encoding/q059-gc-e-test.qst-quest59.bin
echo "... check decoded dat file"
bindiff system/quests/retrieval/q059-gc.dat tests/qst-encoding/q059-gc-e-test.qst-quest59.dat

echo "... encode download qst from system/quests/retrieval/q059-gc-e.bin"
$EXECUTABLE encode-qst --gc-v3 --language=E --bin=system/quests/retrieval/q059-gc-e.bin --dat=system/quests/retrieval/q059-gc.dat tests/qst-encoding/q059-gc-e-test.qst --download --seed=12345678
echo "... check encoded download qst"
bindiff tests/qst-encoding/q059-gc-e-download-expected.qst tests/qst-encoding/q059-gc-e-test.qst

echo "... decode download qst"
$EXECUTABLE decode-qst --gc-v3 tests/qst-encoding/q059-gc-e-test.qst
echo "... check decoded bin file"
bindiff system/quests/retrieval/q059-gc-e.bin tests/qst-encoding/q059-gc-e-test.qst-quest59.bin
echo "... check decoded dat file"
bindiff system/quests/retrieval/q059-gc.dat tests/qst-encoding/q059-gc-e-test.qst-quest59.dat

echo "... clean up"
rm tests/qst-encoding/q059-gc-e-test*
