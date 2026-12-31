# Each executable links the four separate translation units from its own revision.
git config --global --add safe.directory "$PWD"
flags+=(-DFMT_HEADER_ONLY=1 -ffunction-sections -fdata-sections -isystem 3rdparty/unicodelib)
for pkg in tl-expected fast_float mio fmt; do
  flags+=(-isystem "3rdparty/$pkg/include")
done
build() {
  local name=$1 rev=4b8290c700633baaa0e9ebbd2f53e9f6ead6c325 root=/tmp/$1/src/common
  if [[ $name == draft ]]; then rev=a2a66b79b403e0a93d3347bbfa9bce870e06425b; fi
  mkdir -p "/tmp/$name"
  git archive "$rev" src/common | tar -x -C "/tmp/$name" || return 1
  if [[ $name != main && $name != draft ]]; then
    (cd "/tmp/$name" && git apply --unidiff-zero - <"$OLDPWD/prototype921/$name.patch") || return 1
  fi
  python3 prototype921/evolve.py "$name" || return 1
  # Export only the two file-local parser entry points for the differential driver.
  printf '\nstd::vector<RemoteModelEntry> ProbeModels(const std::string& s, std::string* e) {return ParseRegistryJson(s,e); }\n' >>"$root/registry/registry_models.cpp"
  printf '\nnamespace vinput::script {std::vector<RegistryEntry> ProbeScripts(const std::string& s, std::string* e) {return ParseRegistryJson(s,e); }}\n' >>"$root/registry/registry_scripts.cpp"
  "$CXX" "-I/tmp/$name/src" "${flags[@]}" -Wl,--gc-sections prototype921/compare.cc \
    "$root"/registry/{registry_models,registry_scripts,installed_manifest}.cpp "$root"/llm/provider_model_cache.cpp \
    "$root"/utils/{file_utils,path_utils,sandbox}.cpp -o "/tmp/$name/app" || return 1
}
failed=0
for name in lean members tuple seek; do
  if ! build "$name" >"probe-results/$name.log" 2>&1; then
    echo "Build failed: $name"
    head -30 "probe-results/$name.log"
    failed=1
  fi
done
python3 prototype921/evolve.py
exit "$failed"
