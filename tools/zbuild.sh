#!/bin/bash
# Cross-builds ac-fsrfg.dll on Linux/macOS with Zig (mingw-w64 headers, libc++ linked in): pip install ziglang.
# Output: build/ac-fsrfg.dll (UCRT, no VC++ redistributable). Not the MSVC build of CMakeLists.txt.
set -e
cd "$(dirname "$0")/.."
OUT=build; mkdir -p $OUT/obj
FLAGS=(-target x86_64-windows-gnu -std=c++20 -O2 -fms-extensions -Wno-everything -DWIN32_LEAN_AND_MEAN -DNOMINMAX
       -DUNICODE -D_UNICODE "-DACDB_VERSION=\"${ACDB_VERSION:-0.2.3}\"" -DACDB_RUNTIME_SHADER=1 -DACDB_PRAGMA_EXPORTS=1
       -DACDB_FFX_API=1 -D_WINDOWS -Isrc -Ideps/ffx/api/include -Ideps/ffx/framegeneration/include -Ideps/xess/include)
pids=()
for f in src/*.cpp; do
  python3 -m ziglang c++ "${FLAGS[@]}" -c "$f" -o "$OUT/obj/$(basename "$f" .cpp).o" &
  pids+=($!)
  if (( ${#pids[@]} >= 4 )); then wait "${pids[0]}"; pids=("${pids[@]:1}"); fi
done
for p in "${pids[@]}"; do wait "$p"; done
python3 -m ziglang c++ -target x86_64-windows-gnu -shared -O2 -s -o $OUT/ac-fsrfg.dll $OUT/obj/*.o \
  -ladvapi32 -lshell32 -lole32 -luser32 -lkernel32
ls -la $OUT/ac-fsrfg.dll
