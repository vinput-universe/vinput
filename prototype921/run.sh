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
    [[ $mode == 0 && $CXX == clang* ]] && grep -q 'external<' "probe-results/mode$mode.err" || exit 1
  fi
done
"$CXX" "${flags[@]}" prototype921/semantics.cc -o /tmp/semantics
/tmp/semantics | tee probe-results/semantics.txt
mkdir -p /tmp/catalog
for kind in models providers adapters triggers receivers; do
  curl --retry 3 -fsSL "https://raw.githubusercontent.com/vinput-universe/vinput-registry/5277c86272a31aeb101128839fe3961abb6d11db/registry/$kind.json" -o "/tmp/catalog/$kind.json"
done
failures=0
for phase in sherpa diff; do
  if [[ -f "prototype921/$phase.sh" ]]; then
    bash -eo pipefail -c "$(declare -p flags); source prototype921/$phase.sh" || failures=1
  fi
done
exit "$failures"
