#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <glaze/json/json_t.hpp>
#include <ios>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>
#if defined(__linux__)
#include <sys/inotify.h>
#endif

#include "common/asr/hotword_utils.h"
#include "common/asr/model_manager.h"
#include "common/asr/model_manifest.h"
#include "common/asr/selection.h"
#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/json/json_access.h"
#include "common/registry/registry_cache.h"
#include "common/registry/registry_models.h"
#include "common/utils/expected.h"
#include "common/utils/file_utils.h"
#include "common/utils/scope_guard.h"
#include "common/utils/unique_fd.h"

#include "config.h"
#include "scoped_xdg_config.h"

namespace fs = std::filesystem;

namespace {

void AssertTrue(bool condition, const char* message, const char* file, int line) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s at %s:%d\n", message, file, line);
    std::abort();
  }
}

#define TEST_ASSERT(cond) AssertTrue((cond), #cond, __FILE__, __LINE__)

// RAII guard for a unique temporary model base directory.
struct TempBaseDir {
  std::unique_ptr<vinput::file::ScopedTempDir> holder;
  fs::path path;

  TempBaseDir() {
    std::string error;
    holder = vinput::file::ScopedTempDir::Create("", ".tmp-vinput-model-manager-", &error);
    TEST_ASSERT(holder != nullptr);
    // Canonicalize so that symlinked temp roots (e.g. /tmp on some distros)
    // match the canonical paths produced by model metadata resolution.
    path = fs::weakly_canonical(holder->Path());
  }

  ~TempBaseDir() = default;

  TempBaseDir(const TempBaseDir&) = delete;
  TempBaseDir& operator=(const TempBaseDir&) = delete;
  TempBaseDir(TempBaseDir&&) = delete;
  TempBaseDir& operator=(TempBaseDir&&) = delete;
};

void WriteFile(const fs::path& path, const std::string& content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
  out.close();
  TEST_ASSERT(out.good());
  TEST_ASSERT(fs::exists(path));
}

std::vector<glz::json_t> IgnoredJsonValues(std::string_view text_value = "") {
  return {glz::json_t(),
          glz::json_t(false),
          glz::json_t(42),
          glz::json_t(std::string(text_value)),
          glz::json_t(glz::json_t::array_t{}),
          glz::json_t(glz::json_t::object_t{})};
}

// Creates base/<engine>/<name>/ with a valid vinput-model.json, tokens and a
// model weight file. Returns the model id (model.<engine>.<name>).
std::string CreateValidModel(const fs::path& base, const std::string& engine,
                             const std::string& name) {
  const fs::path dir = base / engine / name;
  fs::create_directories(dir);
  WriteFile(dir / "tokens.txt", "<blk> 0\n");
  WriteFile(dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "language": "zh",
  "supports_hotwords": true,
  "size_bytes": 42,
  "model": {
    "tokens": "tokens.txt",
    "transducer": {"encoder": "encoder.onnx", "decoder": "decoder.onnx", "joiner": "joiner.onnx"}
  }
})json");
  return "model." + engine + "." + name;
}

void TestAsrSelection() {
  using vinput::asr::ApplySelection;
  const TempBaseDir temp;
  const ModelManager models(temp.path.string());
  const auto id = CreateValidModel(temp.path, "sherpa", "test");
  CoreConfig config;
  CommandAsrProvider command;
  command.id = "custom.streaming";
  command.command = "test";
  LocalAsrProvider local;
  local.id = "local";
  local.hotwordsFile = "custom.txt";
  local.model = "previous";
  config.asr.providers = {command, local};
  TEST_ASSERT(ApplySelection(config, command.id, models).has_value());
  TEST_ASSERT(!ApplySelection(config, local.id, models));
  TEST_ASSERT(!ApplySelection(config, "unknown", models));
  TEST_ASSERT(!ApplySelection(config, "sherpa-onnx", models));
  TEST_ASSERT(!ApplySelection(config, "model.sherpa", models));
  TEST_ASSERT(!ApplySelection(config, "model.sherpa.missing", models));
  TEST_ASSERT(config.asr.activeProvider == command.id);
  TEST_ASSERT(CoreConfigView(config).PreferredLocalModel() == "previous");
#if VINPUT_ENABLE_LOCAL_ASR
  TEST_ASSERT(ApplySelection(config, id, models).has_value());
  TEST_ASSERT(config.asr.activeProvider == local.id);
  TEST_ASSERT(CoreConfigView(config).PreferredLocalModel() == id);
  TEST_ASSERT(std::get<LocalAsrProvider>(config.asr.providers.back()).hotwordsFile == "custom.txt");
#else
  TEST_ASSERT(!ApplySelection(config, id, models));
#endif
  command.id = id;
  config.asr.providers.emplace_back(command);
  TEST_ASSERT(!ApplySelection(config, id, models));
}

void TestBrokenModelSelection() {
  const TempBaseDir temp;
  const ModelManager models(temp.path.string());
  const auto id = CreateValidModel(temp.path, "sherpa", "broken");
  WriteFile(temp.path / "sherpa" / "broken" / "vinput-model.json", "{}");
  CoreConfig config;
  LocalAsrProvider local;
  local.id = "local";
  config.asr.providers = {local};
  TEST_ASSERT(!vinput::asr::ApplySelection(config, id, models));
  TEST_ASSERT(config.asr.activeProvider.empty());
}

void TestModelIdPathMapping() {
  TEST_ASSERT(ModelManager::RelativePathForId("model.sherpa.zipformer") ==
              fs::path("sherpa") / "zipformer");
  TEST_ASSERT(ModelManager::RelativePathForId("model.a.b.c") == fs::path("a") / "b.c");
  TEST_ASSERT(ModelManager::RelativePathForId("").empty());
  TEST_ASSERT(ModelManager::RelativePathForId("model").empty());
  TEST_ASSERT(ModelManager::RelativePathForId("model.only").empty());
  TEST_ASSERT(ModelManager::RelativePathForId("model.a..b").empty());
  TEST_ASSERT(ModelManager::RelativePathForId("model/a/b").empty());

  TEST_ASSERT(ModelManager::IdFromRelativePath(fs::path("sherpa") / "zipformer") ==
              "model.sherpa.zipformer");
  TEST_ASSERT(ModelManager::IdFromRelativePath(fs::path("sherpa")).empty());
  TEST_ASSERT(ModelManager::IdFromRelativePath(fs::path("a") / "b" / "c").empty());
  TEST_ASSERT(ModelManager::IdFromRelativePath(fs::path("..") / "b").empty());
}

void TestModelDirComposition() {
  const TempBaseDir temp;
  const ModelManager manager(temp.path.string());
  TEST_ASSERT(manager.ModelDir("model.sherpa.zipformer") == temp.path / "sherpa" / "zipformer");
  TEST_ASSERT(manager.ModelDir("invalid id").empty());
}

void TestFileBorrowsStablePaths() {
  ModelInfo info;
  info.files = {{"model", "/models/example/encoder-with-a-long-name.onnx"}, {"optional", ""}};
  const auto& path = info.File("model");
  const auto& repeated = info.File("model");
  TEST_ASSERT(path == "/models/example/encoder-with-a-long-name.onnx");
  TEST_ASSERT(&path == &repeated);
  TEST_ASSERT(path.c_str() == repeated.c_str());

  const auto& missing = info.File("missing");
  const auto& another_missing = info.File("another-missing");
  TEST_ASSERT(missing.empty() && info.File("optional").empty());
  TEST_ASSERT(&missing == &another_missing);
}

void TestLoadModelSuccess() {
  const TempBaseDir temp;
  const std::string id = CreateValidModel(temp.path, "sherpa", "zipformer");

  const ModelManager manager(temp.path.string());
  auto info = manager.Load(id);
  TEST_ASSERT(info.has_value());
  TEST_ASSERT(info->backend == "sherpa-offline");
  TEST_ASSERT(info->runtime == "offline");
  TEST_ASSERT(info->family == "transducer");
  TEST_ASSERT(info->language == "zh");
  TEST_ASSERT(info->supports_hotwords);
  TEST_ASSERT(!info->supports_token_timestamps);
  TEST_ASSERT(info->size_bytes == 42);
  TEST_ASSERT(info->rejected_files.empty());
  TEST_ASSERT(info->File("tokens") == (temp.path / "sherpa" / "zipformer" / "tokens.txt").string());
  TEST_ASSERT(info->File("encoder") ==
              (temp.path / "sherpa" / "zipformer" / "encoder.onnx").string());

  // Monadic chaining over the Expected result.
  auto family_upper = manager.Load(id).transform([](const ModelInfo& m) {
    std::string family = m.family;
    for (auto& c : family) {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return family;
  });
  TEST_ASSERT(family_upper.has_value());
  TEST_ASSERT(*family_upper == "TRANSDUCER");
}

void TestLoadMissingModel() {
  const TempBaseDir temp;
  const ModelManager manager(temp.path.string());

  const auto info = manager.Load("model.sherpa.missing");
  TEST_ASSERT(!info.has_value());
  TEST_ASSERT(info.error().find("model directory") != std::string::npos);
}

void TestLoadInvalidJson() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "broken";
  fs::create_directories(dir);
  WriteFile(dir / "vinput-model.json", "{not valid json");

  const ModelManager manager(temp.path.string());
  const auto info = manager.Load("model.sherpa.broken");
  TEST_ASSERT(!info.has_value());
  TEST_ASSERT(info.error().find("failed to parse") != std::string::npos);
}

void TestLoadRejectsPathEscape() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "escape";
  fs::create_directories(dir);
  WriteFile(dir / "tokens.txt", "<blk> 0\n");
  WriteFile(dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "model": {
    "tokens": "../../outside.txt",
    "transducer": {"encoder": "encoder.onnx"}
  }
})json");

  const ModelManager manager(temp.path.string());
  const auto result = manager.Load("model.sherpa.escape");
  TEST_ASSERT(!result.has_value());
  TEST_ASSERT(result.error().find("out-of-bounds") != std::string::npos);
}

void TestExplicitFamilyAssetFields() {
  const TempBaseDir temp;
  const fs::path sense_dir = temp.path / "sherpa" / "sense";
  fs::create_directories(sense_dir);
  WriteFile(sense_dir / "tokens.txt", "<blk> 0\n");
  WriteFile(sense_dir / "nested-tokens.txt", "<blk> 0\n");
  WriteFile(sense_dir / "model.onnx", "fake-onnx-weights");
  WriteFile(sense_dir / "vinput-model.json", R"json({
  "family": "sense_voice",
  "language": "zh",
  "model": {
    "tokens": "tokens.txt",
    "sense_voice": {
      "model": "model.onnx",
      "tokens": "nested-tokens.txt",
      "language": "zh",
      "task": "transcribe",
      "system_prompt": "transcribe verbatim",
      "use_itn": true
    }
  }
})json");
  const ModelManager sense(temp.path.string());
  const auto info = sense.Load("model.sherpa.sense");
  TEST_ASSERT(info.has_value() && info->rejected_files.empty());
  TEST_ASSERT(info->File("model") == (sense_dir / "model.onnx").string());
  TEST_ASSERT(info->File("tokens") == (sense_dir / "tokens.txt").string());
  TEST_ASSERT(info->files.size() == 2);
  TEST_ASSERT(!info->files.contains("language"));
  TEST_ASSERT(!info->files.contains("task"));
  TEST_ASSERT(!info->files.contains("system_prompt"));
  TEST_ASSERT(!info->files.contains("use_itn"));

  const fs::path escape_dir = temp.path / "sherpa" / "escape-family";
  fs::create_directories(escape_dir);
  WriteFile(escape_dir / "tokens.txt", "<blk> 0\n");
  WriteFile(escape_dir / "decoder.onnx", "fake-decoder");
  WriteFile(escape_dir / "joiner.onnx", "fake-joiner");
  WriteFile(escape_dir / "vinput-model.json", R"json({
  "family": "transducer",
  "model": {
    "tokens": "tokens.txt",
    "transducer": {
      "encoder": "../../outside.onnx",
      "decoder": "decoder.onnx",
      "joiner": "joiner.onnx"
    }
  }
})json");
  const ModelManager escape(temp.path.string());
  const auto validation = escape.Load("model.sherpa.escape-family");
  TEST_ASSERT(!validation.has_value());
  TEST_ASSERT(validation.error().find("out-of-bounds") != std::string::npos);
}

void TestLoadRejectsMissingAssets() {
  const TempBaseDir temp;

  // tokens.txt declared but absent on disk.
  const fs::path dir = temp.path / "sherpa" / "notokens";
  fs::create_directories(dir);
  WriteFile(dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "model": {
    "tokens": "tokens.txt",
    "transducer": {"encoder": "encoder.onnx"}
  }
})json");

  const ModelManager manager(temp.path.string());
  const auto result = manager.Load("model.sherpa.notokens");
  TEST_ASSERT(!result.has_value());
  TEST_ASSERT(result.error().find("tokens file not found") != std::string::npos);
}

void TestLoadRejectsMissingFamily() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "nofamily";
  fs::create_directories(dir);
  WriteFile(dir / "vinput-model.json", R"json({"backend": "sherpa-offline"})json");

  const ModelManager manager(temp.path.string());
  const auto result = manager.Load("model.sherpa.nofamily");
  TEST_ASSERT(!result.has_value());
  TEST_ASSERT(result.error().find("family") != std::string::npos);
}

void TestLoadById() {
  const TempBaseDir temp;
  const std::string id = CreateValidModel(temp.path, "sherpa", "zipformer");
  const ModelManager manager(temp.path.string());
  TEST_ASSERT(manager.Load(id).has_value());
  TEST_ASSERT(!manager.Load("model.sherpa.nonexistent").has_value());
  TEST_ASSERT(!manager.Load("not-a-model-id").has_value());
}

void TestLoadRejectsInvalidIds() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "working-directory");
  const ModelManager manager(temp.path.string());
  const auto previous_dir = fs::current_path();
  const auto restore_dir = vinput::MakeScopeExit([&]() { fs::current_path(previous_dir); });
  fs::current_path(manager.ModelDir(id));

  // A metadata file in the working directory must not rescue an invalid model ID.
  for (const auto* invalid_id : {"", "model", "model.only", "model.a..b", "model/a/b"}) {
    const auto loaded = manager.Load(invalid_id);
    TEST_ASSERT(!loaded.has_value());
    TEST_ASSERT(loaded.error().starts_with("invalid model id:"));
  }
}

void TestLoadRejectsMissingStructureAndResources() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "resources");
  const ModelManager manager(temp.path.string());
  const auto dir = manager.ModelDir(id);

  fs::remove(dir / "vinput-model.json");
  auto loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("vinput-model.json not found") != std::string::npos);
  fs::create_directory(dir / "vinput-model.json");
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("vinput-model.json not found") != std::string::npos);
  fs::remove(dir / "vinput-model.json");

  WriteFile(dir / "vinput-model.json", R"({"family":"transducer","model":{}})");
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("model.tokens") != std::string::npos);

  WriteFile(dir / "vinput-model.json",
            R"({"family":"transducer","model":{"tokens":"tokens.txt"}})");
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("no model/encoder files") != std::string::npos);

  fs::remove_all(dir);
  WriteFile(dir, "not a directory");
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("model directory does not exist") != std::string::npos);
}

void TestStreamingTokenValidation() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "snapshot");
  const ModelManager manager(temp.path.string());
  const auto dir = manager.ModelDir(id);
  WriteFile(dir / "tokens.txt", "<blk> 0\nhello 1\n");
  WriteFile(dir / "vinput-model.json", R"({
    "backend":"sherpa-streaming","runtime":"online","family":"transducer",
    "supports_hotwords":true,
    "model":{"tokens":"tokens.txt","tokens_buf":"world 1\n",
             "modeling_unit":"cjkchar","transducer":{"encoder":"encoder.onnx"}}
  })");
  const auto loaded = manager.Load(id);
  TEST_ASSERT(loaded.has_value());
  TEST_ASSERT(loaded->File("tokens") == (dir / "tokens.txt").string());
  const auto hotwords = dir / "shared.txt";
  WriteFile(hotwords, "hello\n");
  const auto batch = vinput::asr::LoadTransducerHotwordsForModel(*loaded, hotwords.string());
  TEST_ASSERT(batch.has_value() && batch->hotwords == "hello\n");
  WriteFile(dir / "tokens.txt", "");
  const auto empty = manager.Load(id);
  TEST_ASSERT(!empty.has_value());
  TEST_ASSERT(empty.error().find("tokens file is empty") != std::string::npos);
}

#if defined(__linux__)
bool DrainInotifyAccess(int inotify_fd) {
  alignas(struct inotify_event) char buffer[4096];
  bool saw_access = false;
  for (;;) {
    const std::ptrdiff_t n = ::read(inotify_fd, buffer, sizeof(buffer));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      TEST_ASSERT(n == 0 || errno == EAGAIN || errno == EWOULDBLOCK);
      return saw_access;
    }
    for (std::ptrdiff_t offset = 0; offset < n;) {
      struct inotify_event event{};
      std::memcpy(&event, buffer + offset, sizeof(event));
      saw_access = saw_access || (event.mask & IN_ACCESS) != 0;
      offset += static_cast<std::ptrdiff_t>(sizeof(event) + event.len);
    }
  }
}
#endif

void TestStreamingTokenBoundariesAndNonRegular() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "streaming-bounds");
  const ModelManager manager(temp.path.string());
  const auto dir = manager.ModelDir(id);
  const auto tokens_path = dir / "tokens.txt";
  WriteFile(dir / "vinput-model.json", R"({
    "backend":"sherpa-streaming","runtime":"online","family":"transducer",
    "model":{"tokens":"tokens.txt","transducer":{"encoder":"encoder.onnx"}}
  })");

  // Directory at tokens path must fail without treating it as a token file.
  fs::remove(tokens_path);
  fs::create_directory(tokens_path);
  auto loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("not a regular file") != std::string::npos);
  fs::remove(tokens_path);

  // FIFO at tokens path must fail immediately without blocking.
  TEST_ASSERT(::mkfifo(tokens_path.c_str(), 0600) == 0);
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("not a regular file") != std::string::npos);
  fs::remove(tokens_path);

  // Symlink pointing to a FIFO must also fail immediately without blocking.
  const auto fifo_target = dir / "real.fifo";
  TEST_ASSERT(::mkfifo(fifo_target.c_str(), 0600) == 0);
  fs::create_symlink(fifo_target.filename(), tokens_path);
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("not a regular file") != std::string::npos);
  fs::remove(tokens_path);
  fs::remove(fifo_target);

  // Sparse file at exact 256 MiB limit succeeds; 256 MiB + 1 byte fails.
  WriteFile(tokens_path, "a");
  fs::resize_file(tokens_path, vinput::asr::kMaxStreamingTokenFileBytes);
  loaded = manager.Load(id);
  TEST_ASSERT(loaded.has_value());

  fs::resize_file(tokens_path, vinput::asr::kMaxStreamingTokenFileBytes + 1);
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("exceeds 256 MiB limit") != std::string::npos);

  // Unreadable tokens file must fail inspection when DAC permissions are enforced.
  WriteFile(tokens_path, "<blk> 0\n");
  const auto perms = fs::status(tokens_path).permissions();
  const auto restore_perms = vinput::MakeScopeExit([&]() { fs::permissions(tokens_path, perms); });
  fs::permissions(tokens_path, fs::perms::none);
  const vinput::file::UniqueFd probe_fd(::open(tokens_path.c_str(), O_RDONLY | O_NONBLOCK));
  if (!probe_fd.IsValid()) {
    loaded = manager.Load(id);
    TEST_ASSERT(!loaded.has_value());
    TEST_ASSERT(loaded.error().find("failed to inspect tokens file") != std::string::npos);
  }
}

void TestStreamingSelectionSkipsTokenRead() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "no-body-read");
  const ModelManager manager(temp.path.string());
  const auto dir = manager.ModelDir(id);
  const auto tokens_path = dir / "tokens.txt";
  WriteFile(tokens_path, "<blk> 0\nhello 1\n");
  WriteFile(dir / "vinput-model.json", R"({
    "backend":"sherpa-streaming","runtime":"online","family":"transducer",
    "model":{"tokens":"tokens.txt","transducer":{"encoder":"encoder.onnx"}}
  })");

#if defined(__linux__)
  const vinput::file::UniqueFd ifd(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
  TEST_ASSERT(ifd.IsValid());
  const int wd = ::inotify_add_watch(ifd.Get(), tokens_path.c_str(), IN_ACCESS);
  TEST_ASSERT(wd >= 0);

  TEST_ASSERT(manager.Load(id).has_value());
#if VINPUT_ENABLE_LOCAL_ASR
  CoreConfig config;
  LocalAsrProvider local;
  local.id = "local";
  config.asr.providers = {local};
  TEST_ASSERT(vinput::asr::ApplySelection(config, id, manager).has_value());
#endif
  TEST_ASSERT(!DrainInotifyAccess(ifd.Get()));

  // Positive control: reading 1 byte from tokens.txt must emit IN_ACCESS.
  const vinput::file::UniqueFd rfd(::open(tokens_path.c_str(), O_RDONLY | O_CLOEXEC));
  TEST_ASSERT(rfd.IsValid());
  char byte = 0;
  TEST_ASSERT(::read(rfd.Get(), &byte, 1) == 1);
  TEST_ASSERT(DrainInotifyAccess(ifd.Get()));
#else
  TEST_ASSERT(manager.Load(id).has_value());
#endif
}

void TestOfflineUsesTokenFile() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "offline");
  const ModelManager manager(temp.path.string());
  const auto dir = manager.ModelDir(id);
  WriteFile(dir / "tokens.txt", "hello 1\n");
  WriteFile(dir / "vinput-model.json", R"({
    "backend":"sherpa-offline","family":"transducer","supports_hotwords":true,
    "model":{"tokens":"tokens.txt","tokens_buf":"world 1\n",
             "modeling_unit":"cjkchar","transducer":{"encoder":"encoder.onnx"}}
  })");
  const auto loaded = manager.Load(id);
  TEST_ASSERT(loaded.has_value());
  WriteFile(dir / "tokens.txt", "world 1\n");
  const auto content = vinput::file::ReadTextFile(loaded->File("tokens"));
  TEST_ASSERT(content.has_value() && *content == "world 1\n");
}

void TestLoadFilesystemErrors() {
  const TempBaseDir temp;
  const ModelManager manager(temp.path.string());
  fs::create_directories(temp.path / "sherpa");
  const auto loop_dir = temp.path / "sherpa" / "loop";
  fs::create_directory_symlink(loop_dir.filename(), loop_dir);
  auto loaded = manager.Load("model.sherpa.loop");
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("failed to inspect model path") != std::string::npos);
  TEST_ASSERT(loaded.error().find(loop_dir.string()) != std::string::npos);

  const auto id = CreateValidModel(temp.path, "sherpa", "fixture");
  const auto metadata = manager.ModelDir(id) / "vinput-model.json";
  fs::remove(metadata);
  fs::create_symlink(metadata.filename(), metadata);
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("failed to inspect model path") != std::string::npos);
  TEST_ASSERT(loaded.error().find(metadata.string()) != std::string::npos);
  fs::remove(metadata);
  fs::create_symlink("missing.json", metadata);
  loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("vinput-model.json not found") != std::string::npos);
}

void TestLoadPermissionErrors() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "denied");
  const ModelManager manager(temp.path.string());
  const auto engine = temp.path / "sherpa";
  const auto permissions = fs::status(engine).permissions();
  const auto restore_permissions =
      vinput::MakeScopeExit([&]() { fs::permissions(engine, permissions); });
  fs::permissions(engine, fs::perms::none);
  std::error_code ec;
  (void)fs::status(manager.ModelDir(id), ec);
  if (!ec) {
    std::printf("Skipping denied-search test: process bypasses directory permissions.\n");
    return;
  }
  const auto loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("failed to inspect model path") != std::string::npos);
}

void TestListModelsAndListDetailed() {
  const TempBaseDir temp;
  const std::string id_a = CreateValidModel(temp.path, "sherpa", "alpha");
  const std::string id_b = CreateValidModel(temp.path, "funasr", "beta");

  // A broken model: unparsable metadata must surface as ModelState::Broken.
  const fs::path broken_dir = temp.path / "sherpa" / "broken";
  fs::create_directories(broken_dir);
  WriteFile(broken_dir / "vinput-model.json", "{not valid json");

  const ModelManager manager(temp.path.string());
  const auto ids = manager.ListModels();
  TEST_ASSERT(ids.size() == 3);
  TEST_ASSERT(ids[0] == "model.funasr.beta");
  TEST_ASSERT(ids[1] == "model.sherpa.alpha");
  TEST_ASSERT(ids[2] == "model.sherpa.broken");

  const auto detailed = manager.ListDetailed(id_a);
  TEST_ASSERT(detailed.size() == 3);
  for (const auto& summary : detailed) {
    if (summary.id == id_a) {
      TEST_ASSERT(summary.state == ModelState::Active);
      TEST_ASSERT(summary.model_type == "transducer");
      TEST_ASSERT(summary.language == "zh");
      TEST_ASSERT(summary.supports_hotwords);
      TEST_ASSERT(!summary.supports_token_timestamps);
      TEST_ASSERT(summary.size_bytes == 42);
    } else if (summary.id == id_b) {
      TEST_ASSERT(summary.state == ModelState::Installed);
    } else {
      TEST_ASSERT(summary.state == ModelState::Broken);
    }
  }
}

void TestRemoveModel() {
  const TempBaseDir temp;
  const std::string id = CreateValidModel(temp.path, "sherpa", "zipformer");
  const fs::path model_dir = temp.path / "sherpa" / "zipformer";

  const ModelManager manager(temp.path.string());
  TEST_ASSERT(fs::exists(model_dir));
  TEST_ASSERT(manager.Remove(id).has_value());
  TEST_ASSERT(!fs::exists(model_dir));

  // Removing again must fail: directory no longer exists.
  const auto again = manager.Remove(id);
  TEST_ASSERT(!again.has_value());
  TEST_ASSERT(again.error().find("does not exist") != std::string::npos);

  // Invalid ids are rejected before touching the filesystem.
  TEST_ASSERT(!manager.Remove("not-a-model-id").has_value());
  TEST_ASSERT(!manager.Remove("model.a..b").has_value());
}

void TestRemoveRejectsBaseDirEscape() {
  const TempBaseDir temp;
  const ModelManager manager(temp.path.string());

  // An id whose canonical path would resolve outside the base dir is rejected
  // by the id grammar itself (path separators are forbidden in model ids).
  const auto result = manager.Remove("model....evil");
  TEST_ASSERT(!result.has_value());
  TEST_ASSERT(result.error().find("invalid model id") != std::string::npos);
}

void TestSupportsTokenTimestampsMetadata() {
  const TempBaseDir temp;

  const fs::path timed_dir = temp.path / "sherpa" / "timed";
  fs::create_directories(timed_dir);
  WriteFile(timed_dir / "tokens.txt", "<blk> 0\n");
  WriteFile(timed_dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(timed_dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "language": "zh",
  "supports_hotwords": false,
  "supports_token_timestamps": true,
  "size_bytes": 128,
  "model": {
    "tokens": "tokens.txt",
    "transducer": {"encoder": "encoder.onnx"}
  }
})json");

  const fs::path bad_type_dir = temp.path / "sherpa" / "badts";
  fs::create_directories(bad_type_dir);
  WriteFile(bad_type_dir / "tokens.txt", "<blk> 0\n");
  WriteFile(bad_type_dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(bad_type_dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "transducer",
  "supports_token_timestamps": "yes",
  "model": {
    "tokens": "tokens.txt",
    "transducer": {"encoder": "encoder.onnx"}
  }
})json");

  const ModelManager timed_mgr(temp.path.string());
  const auto info = timed_mgr.Load("model.sherpa.timed");
  TEST_ASSERT(info.has_value());
  TEST_ASSERT(info->supports_token_timestamps);

  const ModelManager manager(temp.path.string());
  const auto bad_info = manager.Load("model.sherpa.badts");
  TEST_ASSERT(bad_info.has_value());
  TEST_ASSERT(!bad_info->supports_token_timestamps);

  const auto detailed = manager.ListDetailed("model.sherpa.badts");
  TEST_ASSERT(detailed.size() == 2);
  for (const auto& summary : detailed) {
    if (summary.id == "model.sherpa.timed") {
      TEST_ASSERT(summary.state == ModelState::Installed);
      TEST_ASSERT(summary.supports_token_timestamps);
    } else {
      TEST_ASSERT(summary.id == "model.sherpa.badts");
      TEST_ASSERT(summary.state == ModelState::Active);
      TEST_ASSERT(!summary.supports_token_timestamps);
    }
  }

  RemoteModelEntry remote_default;
  remote_default.vinput_model = glz::json_t(glz::json_t::object_t{});
  TEST_ASSERT(!remote_default.supports_token_timestamps());

  RemoteModelEntry remote_timed;
  remote_timed.vinput_model = glz::json_t(glz::json_t::object_t{
      {"supports_token_timestamps", true},
  });
  TEST_ASSERT(remote_timed.supports_token_timestamps());
}

void TestSharedModelMetadataBehavior() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "metadata";
  fs::create_directories(dir);
  WriteFile(dir / "tokens.txt", "<blk> 0\n");
  WriteFile(dir / "encoder.onnx", "fake-onnx-weights");
  WriteFile(dir / "vinput-model.json", R"json({
  "family": "transducer",
  "model": {"tokens": "tokens.txt", "transducer": {"encoder": "encoder.onnx"}}
})json");
  const ModelManager manager(temp.path.string());
  const auto info = manager.Load("model.sherpa.metadata");
  TEST_ASSERT(info.has_value());
  TEST_ASSERT(info->language == "auto");
  TEST_ASSERT(!info->supports_hotwords && !info->supports_token_timestamps);
  TEST_ASSERT(info->size_bytes == 0);
  const auto summaries = manager.ListDetailed("model.sherpa.metadata");
  TEST_ASSERT(summaries.size() == 1);
  TEST_ASSERT(summaries[0].state == ModelState::Active);
  TEST_ASSERT(summaries[0].language == "auto");
  TEST_ASSERT(summaries[0].size_bytes == 0);

  WriteFile(dir / "vinput-model.json", R"json({
  "family": "transducer",
  "language": 42,
  "supports_hotwords": 1,
  "size_bytes": "bad",
  "model": {"tokens": "tokens.txt", "transducer": {"encoder": "encoder.onnx"}}
})json");
  const auto broken = manager.ListDetailed("");
  TEST_ASSERT(broken.size() == 1 && broken[0].state == ModelState::Broken);
  const auto lenient = manager.Load("model.sherpa.metadata");
  TEST_ASSERT(lenient.has_value());
  TEST_ASSERT(lenient->language == "auto");
  TEST_ASSERT(!lenient->supports_hotwords);
  TEST_ASSERT(lenient->size_bytes == 0);

  WriteFile(dir / "vinput-model.json", R"json({
  "family": "transducer",
  "size_bytes": -1,
  "model": {"tokens": "tokens.txt", "transducer": {"encoder": "encoder.onnx"}}
})json");
  const auto negative = manager.Load("model.sherpa.metadata");
  TEST_ASSERT(negative.has_value());
  TEST_ASSERT(negative->size_bytes == 0);
  const auto negative_summaries = manager.ListDetailed("model.sherpa.metadata");
  TEST_ASSERT(negative_summaries.size() == 1);
  TEST_ASSERT(negative_summaries[0].state == ModelState::Active);
  TEST_ASSERT(negative_summaries[0].size_bytes == 0);

  RemoteModelEntry legacy;
  legacy.vinput_model = glz::json_t(glz::json_t::object_t{{"model_type", "legacy"}});
  TEST_ASSERT(legacy.model_type() == "legacy");
  TEST_ASSERT(legacy.Manifest().family == "legacy");
  RemoteModelEntry canonical;
  canonical.vinput_model =
      glz::json_t(glz::json_t::object_t{{"family", "transducer"}, {"model_type", "legacy"}});
  TEST_ASSERT(canonical.model_type() == "transducer");
  TEST_ASSERT(canonical.Manifest().family == "transducer");
  RemoteModelEntry empty_family;
  empty_family.vinput_model =
      glz::json_t(glz::json_t::object_t{{"family", ""}, {"model_type", "legacy"}});
  TEST_ASSERT(empty_family.model_type().empty());
  TEST_ASSERT(empty_family.Manifest().family.empty());
  for (const auto& non_string :
       {glz::json_t(), glz::json_t(false), glz::json_t(42), glz::json_t(glz::json_t::array_t{}),
        glz::json_t(glz::json_t::object_t{})}) {
    RemoteModelEntry invalid_family;
    invalid_family.vinput_model =
        glz::json_t(glz::json_t::object_t{{"family", non_string}, {"model_type", "legacy"}});
    TEST_ASSERT(invalid_family.model_type() == "legacy");
    TEST_ASSERT(invalid_family.Manifest().family == "legacy");
  }
}

void TestRuntimeLanguageHintCompatibility() {
  ModelInfo info;
  info.family = "sense_voice";
  const auto family_config = [&](std::string_view key, const glz::json_t& value) {
    info.model_config = glz::json_t(glz::json_t::object_t{
        {"sense_voice", glz::json_t(glz::json_t::object_t{{std::string(key), value}})},
    });
  };

  info.language = "zh";
  TEST_ASSERT(info.RuntimeLanguageHint() == "zh");
  family_config("language", glz::json_t("en"));
  TEST_ASSERT(info.RuntimeLanguageHint() == "en");
  family_config("src_lang", glz::json_t("fr"));
  TEST_ASSERT(info.RuntimeLanguageHint() == "fr");
  info.model_config = glz::json_t(glz::json_t::object_t{
      {"sense_voice", glz::json_t(glz::json_t::object_t{{"language", glz::json_t(42)},
                                                        {"src_lang", glz::json_t("de")}})}});
  TEST_ASSERT(info.RuntimeLanguageHint() == "de");
  family_config("language", glz::json_t(""));
  TEST_ASSERT(info.RuntimeLanguageHint().empty());
  info.model_config["sense_voice"]["src_lang"] = "fr";
  TEST_ASSERT(info.RuntimeLanguageHint().empty());
  info.model_config["sense_voice"] = 42;
  TEST_ASSERT(info.RuntimeLanguageHint() == "zh");

  info.model_config = glz::json_t(glz::json_t::object_t{});
  info.language = "zh_en";
  TEST_ASSERT(info.RuntimeLanguageHint().empty());
  info.language = "multilingual";
  TEST_ASSERT(info.RuntimeLanguageHint().empty());
  info.language = "zh-hans";
  TEST_ASSERT(info.RuntimeLanguageHint() == "zh-hans");
  info.language = "auto";
  TEST_ASSERT(info.RuntimeLanguageHint() == "auto");
  info.language = "ZH";
  TEST_ASSERT(info.RuntimeLanguageHint().empty());
}

void TestOptionalObjectMetadataFallbacks() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "optional-objects");
  const ModelManager manager(temp.path.string());
  const auto valid = manager.Load(id);
  TEST_ASSERT(valid.has_value());
  const auto metadata_path = manager.ModelDir(id) / "vinput-model.json";
  glz::json_t metadata(
      glz::json_t::object_t{{"family", "transducer"}, {"model", valid->model_config}});

  for (const auto& value : IgnoredJsonValues("not an object")) {
    metadata["recognizer"] = value;
    WriteFile(metadata_path, vinput::json::ToText(metadata));
    const auto loaded = manager.Load(id);
    TEST_ASSERT(loaded.has_value() && loaded->files == valid->files);
    TEST_ASSERT(loaded->recognizer_config.is_object());
    TEST_ASSERT(loaded->recognizer_config.get<glz::json_t::object_t>().empty());

    metadata["recognizer"] = glz::json_t(glz::json_t::object_t{
        {"lm_config", value}, {"ctc_fst_decoder_config", value}, {"hr", value}});
    WriteFile(metadata_path, vinput::json::ToText(metadata));
    const auto nested = manager.Load(id);
    TEST_ASSERT(nested.has_value() && nested->files == valid->files);

    metadata["model"] = value;
    WriteFile(metadata_path, vinput::json::ToText(metadata));
    const auto invalid = manager.Load(id);
    TEST_ASSERT(!invalid.has_value());
    TEST_ASSERT(invalid.error().find("model.tokens") != std::string::npos);
    metadata["model"] = valid->model_config;

    metadata["model"]["telespeech_ctc"] = "encoder.onnx";
    metadata["model"]["transducer"] = value;
    WriteFile(metadata_path, vinput::json::ToText(metadata));
    const auto family = manager.Load(id);
    TEST_ASSERT(family.has_value() && family->files.size() == 2);
    TEST_ASSERT(family->File("encoder").empty());
    TEST_ASSERT(family->File("telespeech_ctc") == (manager.ModelDir(id) / "encoder.onnx").string());
    metadata["model"] = valid->model_config;
  }
}

void TestOptionalResourceValueFallbacks() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "optional-files");
  const ModelManager manager(temp.path.string());
  const auto valid = manager.Load(id);
  TEST_ASSERT(valid.has_value());
  glz::json_t metadata(
      glz::json_t::object_t{{"family", "transducer"}, {"model", valid->model_config}});

  for (const auto& value : IgnoredJsonValues()) {
    metadata["model"]["bpe_vocab"] = value;
    metadata["model"]["bpe_model"] = value;
    metadata["model"]["transducer"]["preprocessor"] = value;
    metadata["recognizer"] = glz::json_t(glz::json_t::object_t{
        {"hotwords_file", value},
        {"rule_fsts", value},
        {"rule_fars", value},
        {"lm_config", glz::json_t(glz::json_t::object_t{{"model", value}})},
        {"ctc_fst_decoder_config", glz::json_t(glz::json_t::object_t{{"graph", value}})},
        {"hr", glz::json_t(glz::json_t::object_t{{"lexicon", value}, {"rule_fsts", value}})}});
    WriteFile(manager.ModelDir(id) / "vinput-model.json", vinput::json::ToText(metadata));
    const auto loaded = manager.Load(id);
    TEST_ASSERT(loaded.has_value() && loaded->files == valid->files);
    TEST_ASSERT(loaded->rejected_files.empty());
    TEST_ASSERT(vinput::json::ToText(loaded->recognizer_config) ==
                vinput::json::ToText(metadata["recognizer"]));
  }
}

void TestRecognizerResourceRoles() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "recognizer-files");
  const ModelManager manager(temp.path.string());
  const auto valid = manager.Load(id);
  TEST_ASSERT(valid.has_value());
  glz::json_t metadata(
      glz::json_t::object_t{{"family", "transducer"}, {"model", valid->model_config}});
  metadata["recognizer"] = glz::json_t(glz::json_t::object_t{
      {"hotwords_file", "tokens.txt"},
      {"rule_fsts", "tokens.txt"},
      {"rule_fars", "tokens.txt"},
      {"lm_config", glz::json_t(glz::json_t::object_t{{"model", "tokens.txt"}})},
      {"ctc_fst_decoder_config", glz::json_t(glz::json_t::object_t{{"graph", "tokens.txt"}})},
      {"hr", glz::json_t(
                 glz::json_t::object_t{{"lexicon", "tokens.txt"}, {"rule_fsts", "tokens.txt"}})}});
  WriteFile(manager.ModelDir(id) / "vinput-model.json", vinput::json::ToText(metadata));
  const auto loaded = manager.Load(id);
  TEST_ASSERT(loaded.has_value());
  for (const auto* role :
       {"lm", "hotwords_file", "rule_fsts", "rule_fars", "graph", "hr_lexicon", "hr_rule_fsts"}) {
    TEST_ASSERT(loaded->File(role) == (manager.ModelDir(id) / "tokens.txt").string());
  }
  TEST_ASSERT(loaded->File("model").empty());
  TEST_ASSERT(loaded->File("lexicon").empty());
}

void TestAuxiliaryResourcesDoNotCountAsModel() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "auxiliary-files");
  const ModelManager manager(temp.path.string());
  WriteFile(manager.ModelDir(id) / "vinput-model.json", R"json({
    "family": "transducer",
    "model": {
      "tokens": "tokens.txt", "bpe_vocab": "tokens.txt", "bpe_model": "tokens.txt",
      "transducer": {"tokenizer": "tokens.txt"}
    },
    "recognizer": {
      "hotwords_file": "tokens.txt", "rule_fsts": "tokens.txt", "rule_fars": "tokens.txt",
      "lm_config": {"model": "tokens.txt"},
      "ctc_fst_decoder_config": {"graph": "tokens.txt"},
      "hr": {"lexicon": "tokens.txt", "rule_fsts": "tokens.txt"}
    }
  })json");
  const auto loaded = manager.Load(id);
  TEST_ASSERT(!loaded.has_value());
  TEST_ASSERT(loaded.error().find("no model/encoder files") != std::string::npos);
}

void TestRequiredTokenizerFamilies() {
  const TempBaseDir temp;
  const auto id = CreateValidModel(temp.path, "sherpa", "tokenizer-files");
  const ModelManager manager(temp.path.string());
  const auto dir = manager.ModelDir(id);
  fs::create_directory(dir / "tokenizer");
  const auto ignored_values = IgnoredJsonValues();
  for (const std::string family : {"funasr_nano", "qwen3_asr"}) {
    const std::string weight_role = family == "funasr_nano" ? "encoder_adaptor" : "encoder";
    glz::json_t metadata(glz::json_t::object_t{
        {"family", family},
        {"model",
         glz::json_t(glz::json_t::object_t{
             {family, glz::json_t(glz::json_t::object_t{{weight_role, "encoder.onnx"}})}})}});
    for (const auto& value : ignored_values) {
      metadata["model"][family]["tokenizer"] = value;
      WriteFile(dir / "vinput-model.json", vinput::json::ToText(metadata));
      const auto missing = manager.Load(id);
      TEST_ASSERT(!missing.has_value());
      TEST_ASSERT(missing.error().find("model.tokenizer") != std::string::npos);
    }
    metadata["model"][family]["tokenizer"] = "missing-tokenizer";
    WriteFile(dir / "vinput-model.json", vinput::json::ToText(metadata));
    const auto missing_file = manager.Load(id);
    TEST_ASSERT(!missing_file.has_value());
    TEST_ASSERT(missing_file.error().find("tokenizer file not found") != std::string::npos);

    metadata["model"][family]["tokenizer"] = "tokenizer";
    WriteFile(dir / "vinput-model.json", vinput::json::ToText(metadata));
    const auto loaded = manager.Load(id);
    TEST_ASSERT(loaded.has_value());
    TEST_ASSERT(loaded->File("tokenizer") == (dir / "tokenizer").string());
    TEST_ASSERT(loaded->File("tokens").empty());
  }
}

void TestFunasrNanoAssetResolution() {
  const TempBaseDir temp;
  const fs::path dir = temp.path / "sherpa" / "funasr-nano";
  fs::create_directories(dir / "tokenizer");
  WriteFile(dir / "encoder_adaptor.int8.onnx", "fake-adaptor");
  WriteFile(dir / "llm.int8.onnx", "fake-llm");
  WriteFile(dir / "embedding.int8.onnx", "fake-embedding");
  WriteFile(dir / "vinput-model.json",
            R"json({
  "backend": "sherpa-offline",
  "runtime": "offline",
  "family": "funasr_nano",
  "language": "zh",
  "model": {
    "funasr_nano": {
      "encoder_adaptor": "encoder_adaptor.int8.onnx",
      "llm": "llm.int8.onnx",
      "embedding": "embedding.int8.onnx",
      "tokenizer": "tokenizer"
    }
  }
})json");

  const std::string id = "model.sherpa.funasr-nano";
  const ModelManager manager(temp.path.string());
  const auto info = manager.Load(id);
  TEST_ASSERT(info.has_value());
  TEST_ASSERT(info->File("encoder_adaptor") == (dir / "encoder_adaptor.int8.onnx").string());
  TEST_ASSERT(info->File("encoder_adapter").empty());
  TEST_ASSERT(info->File("llm") == (dir / "llm.int8.onnx").string());
  TEST_ASSERT(info->File("embedding") == (dir / "embedding.int8.onnx").string());
  TEST_ASSERT(info->File("tokenizer") == (dir / "tokenizer").string());
}

void TestFetchModelRegistryFromCache() {
  const vinput::test::ScopedXdgConfigDir cache_dir("vinput_test_model_registry", "XDG_CACHE_HOME");
  const auto cache_path = vinput::registry::cache::ModelRegistryPath();
  fs::create_directories(cache_path.parent_path());
  WriteFile(cache_path, R"json({
  "unknown_root": true,
  "it\u0065ms": [
    {
      "id": "model.sherpa.demo",
      "short_id": "demo",
      "urls": ["https://example.invalid/demo.tar.bz2", null, "", 42, "mirror"],
      "sha256": "0123456789",
      "size_bytes": 4096,
      "language": "zh_en",
      "vinput_model": {
        "family": "transducer",
        "language": "en",
        "size_bytes": 123,
        "supports_hotwords": true,
        "supports_token_timestamps": true
      },
      "extra": "ignored"
    },
    {
      "id": "model.sherpa.no_urls",
      "urls": [42, ""]
    },
    {
      "id": "model.sherpa.partial",
      "urls": ["valid"],
      "size_bytes": 12.5,
      "language": 123
    },
    {
      "id": "model.sherpa.negative_size",
      "urls": ["https://example.invalid/negative.tar.bz2"],
      "size_bytes": -1
    },
    42
  ]
})json");

  const CoreConfig config;
  std::string error;
  const auto entries = ModelRepository::FetchRegistry(config, {"invalid://offline"}, &error);
  TEST_ASSERT(error.empty());
  TEST_ASSERT(entries.size() == 3);
  TEST_ASSERT(entries[0].id == "model.sherpa.demo");
  TEST_ASSERT(entries[0].short_id == "demo");
  TEST_ASSERT(entries[0].urls.size() == 2);
  TEST_ASSERT(entries[0].urls[1] == "mirror");
  TEST_ASSERT(entries[0].urls[0] == "https://example.invalid/demo.tar.bz2");
  TEST_ASSERT(entries[0].size_bytes == 4096);
  TEST_ASSERT(entries[0].language == "zh_en");
  const auto manifest = entries[0].Manifest();
  TEST_ASSERT(manifest.family == "transducer");
  TEST_ASSERT(manifest.supports_hotwords);
  TEST_ASSERT(manifest.supports_token_timestamps);
  TEST_ASSERT(entries[0].model_type() == "transducer");
  TEST_ASSERT(entries[0].supports_hotwords());
  TEST_ASSERT(entries[0].supports_token_timestamps());
  TEST_ASSERT(entries[1].id == "model.sherpa.partial");
  TEST_ASSERT(entries[1].language.empty());
  TEST_ASSERT(entries[1].size_bytes == 0);
  TEST_ASSERT(entries[2].id == "model.sherpa.negative_size");
  TEST_ASSERT(entries[2].size_bytes == 0);

  WriteFile(cache_path, "{}");
  TEST_ASSERT(ModelRepository::FetchRegistry(config, {"invalid://offline"}, &error).empty());
  TEST_ASSERT(error == "registry JSON is not an object or is missing array field 'items'");
  WriteFile(cache_path, R"({"items":42})");
  TEST_ASSERT(ModelRepository::FetchRegistry(config, {"invalid://offline"}, &error).empty());
  TEST_ASSERT(error == "registry JSON is missing array field 'items'");
  WriteFile(cache_path, R"({"items":[{"id":}]})");
  TEST_ASSERT(ModelRepository::FetchRegistry(config, {"invalid://offline"}, &error).empty());
  TEST_ASSERT(error.starts_with("failed to parse registry JSON:"));
}

} // namespace

int main() {
  TestAsrSelection();
  TestBrokenModelSelection();
  TestModelIdPathMapping();
  TestModelDirComposition();
  TestFileBorrowsStablePaths();
  TestLoadModelSuccess();
  TestLoadMissingModel();
  TestLoadInvalidJson();
  TestLoadRejectsPathEscape();
  TestExplicitFamilyAssetFields();
  TestLoadRejectsMissingAssets();
  TestLoadRejectsMissingFamily();
  TestLoadById();
  TestLoadRejectsInvalidIds();
  TestLoadRejectsMissingStructureAndResources();
  TestStreamingTokenValidation();
  TestStreamingTokenBoundariesAndNonRegular();
  TestStreamingSelectionSkipsTokenRead();
  TestOfflineUsesTokenFile();
  TestLoadFilesystemErrors();
  TestLoadPermissionErrors();
  TestListModelsAndListDetailed();
  TestSupportsTokenTimestampsMetadata();
  TestSharedModelMetadataBehavior();
  TestRuntimeLanguageHintCompatibility();
  TestOptionalObjectMetadataFallbacks();
  TestOptionalResourceValueFallbacks();
  TestRecognizerResourceRoles();
  TestAuxiliaryResourcesDoNotCountAsModel();
  TestRequiredTokenizerFamilies();
  TestFunasrNanoAssetResolution();
  TestFetchModelRegistryFromCache();
  TestRemoveModel();
  TestRemoveRejectsBaseDirEscape();
  std::printf("All test_model_manager cases passed successfully.\n");
  return 0;
}
