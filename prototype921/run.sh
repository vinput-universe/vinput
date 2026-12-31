#!/usr/bin/env bash
set -euo pipefail
mkdir -p probe-results
flags=(-std=c++20 -Wall -Wextra -Werror -include cmake/compat/bit_cast_shim.h -isystem 3rdparty/glaze/include -Isrc)
echo '#include <version>' | "$CXX" -dM -E -x c++ - | grep -E '__GLIBCXX__ |^#define _GLIBCXX_RELEASE ' | tee probe-results/stdlib.txt
for mode in 0 1 2 3 4; do
  if "$CXX" "${flags[@]}" -DMODE="$mode" prototype921/reflection.cc -o /tmp/reflect 2>"probe-results/mode$mode.err"; then
    /tmp/reflect | tee "probe-results/mode$mode.txt"
  else
    head -12 "probe-results/mode$mode.err"
    echo "MODE $mode COMPILE_FAILED"
  fi
done
"$CXX" "${flags[@]}" prototype921/semantics.cc -o /tmp/semantics
/tmp/semantics | tee probe-results/semantics.txt
for phase in diff sherpa; do
  if [[ -f "prototype921/$phase.sh" ]]; then
    source "prototype921/$phase.sh"
  fi
done
