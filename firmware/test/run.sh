#!/bin/sh
# Host tests for the firmware logic: needs g++ and python3 only.
set -e
cd "$(dirname "$0")"
g++ -std=gnu++17 -Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter -Istubs -I../src test_firmware.cpp stubs/impl.cpp -o /tmp/test_firmware
/tmp/test_firmware | grep -v "^Config:\|^cfg:\|^Restarting\|^Config erased"
/tmp/test_firmware dump "Living room" | awk -F'\t' 'NF>=3' > /tmp/disc_named.tsv
/tmp/test_firmware dump | awk -F'\t' 'NF>=3' > /tmp/disc_default.tsv
python3 check_discovery.py /tmp/disc_named.tsv /tmp/disc_default.tsv
