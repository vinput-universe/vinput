# Run production source and the proposed field policy on identical inputs.
git config --global --add safe.directory "$PWD"
flags+=(-DFMT_HEADER_ONLY=1 -ffunction-sections -fdata-sections -Wl,--gc-sections -isystem 3rdparty/unicodelib)
for pkg in tl-expected fast_float mio fmt; do
  flags+=(-isystem "3rdparty/$pkg/include")
done
for name in main draft lean; do
  if [[ $name != draft ]]; then
    rev=4b8290c700633baaa0e9ebbd2f53e9f6ead6c325
  else
    rev=a2a66b79b403e0a93d3347bbfa9bce870e06425b
  fi
  mkdir -p "/tmp/$name"
  git archive "$rev" src/common | tar -x -C "/tmp/$name"
  if [[ $name == lean ]]; then
    (cd /tmp/lean && git apply --unidiff-zero - <"$OLDPWD/prototype921/lean.patch")
  fi
  "$CXX" "-I/tmp/$name/src" "${flags[@]}" prototype921/compare.cc src/common/utils/{file_utils,path_utils,sandbox}.cpp -o "/tmp/$name/app"
done
"$CXX" "${flags[@]}" -DCANDIDATE prototype921/compare.cc -o /tmp/candidate
"$CXX" "${flags[@]}" -DCANDIDATE -DTYPED prototype921/compare.cc -o /tmp/typed
python3 prototype921/matrix.py
"$CXX" "${flags[@]}" prototype921/custom.cc -o /tmp/custom
/tmp/custom | tee probe-results/custom.txt
