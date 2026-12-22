#!/bin/sh
set -e
missing=""
for t in x86_64-elf-gcc x86_64-linux-gnu-gcc nasm xorriso mtools qemu-system-x86_64; do
  command -v "$t" >/dev/null 2>&1 || missing="$missing $t"
done
if [ -n "$missing" ]; then
  echo "Missing tools:$missing"
  exit 1
fi
echo "OK"
