# Disposable probes against release headers and SHA-pinned nightly binaries.
if [[ "$CXX" == clang++-18 && ! -f /etc/apt/sources.list.d/llvm-18.list ]]; then
  fetch() {
    local url=$1 hash=$2 folder=$3
    mkdir -p "$folder"
    curl -fsSL --retry 3 "https://github.com/k2-fsa/sherpa-onnx/releases/download/$url" -o /tmp/probe.tar.bz2
    echo "$hash  /tmp/probe.tar.bz2" | sha256sum -c -
    tar xjf /tmp/probe.tar.bz2 --strip-components=1 -C "$folder"
  }
  fetch v2.0.3/sherpa-onnx-v2.0.3-linux-x64-shared-no-tts.tar.bz2 c16987540bc90cd10bab271023b2dcfb0864892b5af74cb1c9a9c7f1c4efe3af /tmp/release
  fetch nightly/sherpa-onnx-nightly-linux-x64-shared.tar.bz2 2e3341ecaebd22d366e414c999d2990332316d75bc1d708a9d6c8c3d43b39d35 /tmp/nightly
  fetch nightly/sherpa-onnx-nightly-linux-x64-shared-cxx11-abi-lib.tar.bz2 335659c75dbf524693945b5272f8d173d801ab2ccf8d9e06989839c25a079b95 /tmp/nightly
  for version in release nightly; do
    base="/tmp/$version"
    if [[ -f "$base/include/sherpa-onnx/c-api/cxx-api.h" ]]; then
      "$CXX" "${flags[@]}" -isystem "$base/include" prototype921/sherpa.cc -o /tmp/config
      /tmp/config | tee "probe-results/$version.txt"
    fi
  done
  "$CXX" "${flags[@]}" -isystem /tmp/nightly/include prototype921/smoke.cc -L/tmp/nightly/lib -Wl,-rpath-link,/tmp/nightly/lib -lsherpa-onnx-cxx-api -lsherpa-onnx-c-api -o /tmp/smoke
  LD_LIBRARY_PATH=/tmp/nightly/lib /tmp/smoke 2>&1 | tee probe-results/abi.txt
  fetch asr-models/sherpa-onnx-tiny-asr-zipformer-zh-hans-int8.tar.bz2 1d191322991702e86088390862d7b6e6e83792d1abf9a3407d864e08acccda6c /tmp/zh
  "$CXX" "${flags[@]}" -isystem /tmp/nightly/include prototype921/tiny.cc -L/tmp/nightly/lib -Wl,-rpath-link,/tmp/nightly/lib -lsherpa-onnx-cxx-api -lsherpa-onnx-c-api -o /tmp/tiny
  LD_LIBRARY_PATH=/tmp/nightly/lib /tmp/tiny 2>&1 | tee probe-results/tiny.txt
fi
