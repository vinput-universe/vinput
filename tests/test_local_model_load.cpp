#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <glaze/json/json_t.hpp>
#include <glaze/json/read.hpp>
#include <iostream>
#include <sstream>
#include <stdlib.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>
#if defined(__linux__)
#include <sys/inotify.h>
#endif

#include "common/asr/model_manager.h"
#include "common/asr/selection.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/json/json_access.h"
#include "common/registry/registry_cache.h"
#include "common/utils/file_utils.h"
#include "common/utils/path_utils.h"
#include "common/utils/scope_guard.h"
#include "common/utils/unique_fd.h"

#include "daemon/asr/local_asr_model_loader.h"

#include "cli/config/asr_actions.h"
#include "cli/utils/cli_context.h"
#include "cli/utils/formatter.h"

#include "scoped_xdg_config.h"

namespace {

void Expect(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s\n", message);
    std::abort();
  }
}

struct LocalModelFixture {
  vinput::test::ScopedXdgConfigDir config_dir{"vinput_model_load_config"};
  vinput::test::ScopedXdgConfigDir data_dir{"vinput_model_load_data", "XDG_DATA_HOME"};
  vinput::test::ScopedXdgConfigDir cache_dir{"vinput_model_load_cache", "XDG_CACHE_HOME"};
  const std::string id = "model.sherpa.fixture";
  const std::filesystem::path dir = vinput::path::DefaultModelBaseDir() / "sherpa" / "fixture";

  LocalModelFixture() {
    Expect(vinput::file::AtomicWriteTextFile(vinput::path::CoreConfigPath(),
                                             R"({"registry":{"base_urls":[]}})")
               .has_value(),
           "Write an offline CLI configuration");
    std::filesystem::create_directories(dir);
    Expect(vinput::file::AtomicWriteTextFile(dir / "tokens.txt", "<blk> 0\n").has_value(),
           "Write tokens fixture");
    Expect(vinput::file::AtomicWriteTextFile(dir / "model.onnx", "fixture").has_value(),
           "Only model-file presence is required; no inference is performed");
    WriteMetadata(Metadata());
    vinput::test::ScopedXdgConfigDir::WriteLocalI18n(
        R"({"local.fixture.title":"Localized Local ASR"})");
  }

  static glz::json_t Metadata() {
    glz::json_t metadata;
    Expect(!bool(glz::read_json(metadata, R"({
      "backend":"sherpa-offline","runtime":"offline","family":"sense_voice",
      "language":"zh","supports_token_timestamps":true,"size_bytes":42,
      "recognizer":{"decoding_method":"greedy_search"},
      "model":{"tokens":"tokens.txt","sense_voice":{"model":"model.onnx","language":"en"}}
    })")),
           "Parse fixture metadata");
    return metadata;
  }

  void WriteMetadata(const glz::json_t& metadata) const {
    Expect(
        vinput::file::AtomicWriteTextFile(dir / "vinput-model.json", vinput::json::ToText(metadata))
            .has_value(),
        "Write model metadata");
  }
};

void TestDaemonConsumesLoadedMetadata() {
  const LocalModelFixture fixture;
  const CoreConfig config;
  LocalAsrProvider provider;
  provider.id = "local.fixture";
  provider.model = fixture.id;
  provider.hotwordsFile = "provider-hotwords.txt";

  const auto loaded = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(loaded.has_value(), "Daemon must load the installed model without inference");
  Expect(loaded->info.family == "sense_voice", "Preserve parsed model family");
  Expect(loaded->info.supports_token_timestamps, "Preserve parsed capabilities");
  Expect(loaded->info.size_bytes == 42, "Preserve metadata size");
  Expect(loaded->asr_config.language == "en", "Use the model family language hint");
  Expect(loaded->asr_config.hotwords_file == provider.hotwordsFile, "Preserve provider hotwords");
  Expect(loaded->info.File("model") ==
             std::filesystem::weakly_canonical(fixture.dir / "model.onnx").string(),
         "Reuse resolved model assets");
}

void TestCliModelInfoPreservesJsonAndTable() {
  const LocalModelFixture fixture;
  std::ostringstream output;
  std::stringbuf errors;
  auto* old_output = std::cout.rdbuf(output.rdbuf());
  auto* old_errors = std::cerr.rdbuf(&errors);
  const auto restore_streams = vinput::MakeScopeExit([&]() {
    std::cout.rdbuf(old_output);
    std::cerr.rdbuf(old_errors);
  });
  const CliContext json_context{.json_output = true};
  const auto json_formatter = CreateFormatter(json_context);
  Expect(RunAsrConfigModelInfo(fixture.id, *json_formatter, json_context) == 0,
         "CLI must load and display the installed model");
  glz::json_t info;
  Expect(!bool(glz::read_json(info, output.str())), "Model info must remain valid JSON");
  Expect(info.get<glz::json_t::object_t>().size() == 12, "Preserve the model info JSON schema");
  Expect(vinput::json::String(info, "machine_id") == fixture.id, "Preserve machine model ID");
  Expect(vinput::json::String(info, "family") == "sense_voice", "Preserve model family");
  Expect(vinput::json::String(info, "language") == "zh",
         "Show metadata language, not runtime hint");
  Expect(vinput::json::Bool(info, "supports_token_timestamps"), "Preserve timestamp capability");
  Expect(vinput::json::String(vinput::json::Object(info, "resolved_files"), "model") ==
             std::filesystem::weakly_canonical(fixture.dir / "model.onnx").string(),
         "Preserve resolved_files output");
  Expect(vinput::json::String(vinput::json::Object(info, "recognizer"), "decoding_method") ==
             "greedy_search",
         "Preserve dynamic recognizer metadata");

  output.str("");
  const CliContext table_context;
  const auto table_formatter = CreateFormatter(table_context);
  Expect(RunAsrConfigModelInfo(fixture.id, *table_formatter, table_context) == 0,
         "CLI table output must still succeed");
  Expect(output.str().find("sense_voice") != std::string::npos, "Table includes family");
  Expect(output.str().find("file.model") != std::string::npos, "Table includes resolved assets");
  Expect(errors.str().empty(), "Valid model info must not report errors");
}

void TestCliListModelsPreservesJsonAndTable() {
  const LocalModelFixture fixture;
  Expect(vinput::file::AtomicWriteTextFile(vinput::path::CoreConfigPath(),
                                           R"({"registry":{"base_urls":["invalid://offline"]}})")
             .has_value(),
         "Configure offline registry fallback");
  const auto cache_path = vinput::registry::cache::ModelRegistryPath();
  std::filesystem::create_directories(cache_path.parent_path());
  Expect(vinput::file::AtomicWriteTextFile(cache_path, R"json({
    "items": [
      {
        "id": "model.sherpa.fixture",
        "short_id": "fixture-short",
        "urls": ["https://example.invalid/fixture.tar.zst"],
        "size_bytes": 2048,
        "language": "zh_en",
        "vinput_model": {
          "family": "transducer",
          "language": "en",
          "size_bytes": 99,
          "supports_hotwords": true,
          "supports_token_timestamps": false
        }
      },
      {
        "id": "model.sherpa.legacy",
        "short_id": "legacy-short",
        "urls": ["https://example.invalid/legacy.tar.zst"],
        "size_bytes": 1024,
        "language": "ja",
        "vinput_model": {
          "family": 42,
          "model_type": "paraformer",
          "supports_hotwords": false,
          "supports_token_timestamps": true
        }
      },
      {
        "id": "model.sherpa.empty",
        "short_id": "empty-short",
        "urls": ["https://example.invalid/empty.tar.zst"],
        "size_bytes": 512,
        "language": "fr",
        "vinput_model": {
          "family": "",
          "model_type": "paraformer"
        }
      }
    ]
  })json")
             .has_value(),
         "Write cached model registry");

  std::ostringstream output;
  const std::ostringstream errors;
  auto* old_output = std::cout.rdbuf(output.rdbuf());
  auto* old_errors = std::cerr.rdbuf(errors.rdbuf());
  const auto restore_streams = vinput::MakeScopeExit([&]() {
    std::cout.rdbuf(old_output);
    std::cerr.rdbuf(old_errors);
  });

  const CliContext json_context{.json_output = true};
  const auto json_formatter = CreateFormatter(json_context);
  Expect(RunAsrConfigListModels(/*available=*/true, *json_formatter, json_context) == 0,
         "CLI available model list JSON must succeed");
  glz::json_t remote_json;
  Expect(!bool(glz::read_json(remote_json, output.str())), "Available model list must be JSON");
  const auto* remote_arr = remote_json.get_if<glz::json_t::array_t>();
  Expect(remote_arr != nullptr && remote_arr->size() == 3, "Preserve all remote model rows");
  Expect((*remote_arr)[0].get<glz::json_t::object_t>().size() == 11,
         "Preserve remote model JSON schema");
  Expect(vinput::json::String((*remote_arr)[0], "id") == "fixture-short", "Humanize remote ID");
  Expect(vinput::json::String((*remote_arr)[0], "machine_id") == fixture.id,
         "Preserve remote machine_id");
  Expect(vinput::json::String((*remote_arr)[0], "model_type") == "transducer",
         "Preserve remote model_type");
  Expect(vinput::json::String((*remote_arr)[0], "language") == "zh_en",
         "Keep outer registry language");
  Expect(vinput::json::Int64((*remote_arr)[0], "size_bytes") == 2048,
         "Keep outer registry size_bytes");
  Expect(vinput::json::Bool((*remote_arr)[0], "supports_hotwords"),
         "Preserve remote supports_hotwords");
  Expect(!vinput::json::Bool((*remote_arr)[0], "supports_token_timestamps"),
         "Preserve remote supports_token_timestamps");
  Expect(vinput::json::String((*remote_arr)[0], "status") == "installed",
         "Mark locally installed remote model");
  Expect(vinput::json::String((*remote_arr)[1], "model_type") == "paraformer",
         "Fallback non-string family to legacy model_type");
  Expect(vinput::json::Bool((*remote_arr)[1], "supports_token_timestamps"),
         "Preserve second row supports_token_timestamps");
  Expect(vinput::json::String((*remote_arr)[1], "status") == "available",
         "Mark uninstalled remote model");
  Expect(vinput::json::String((*remote_arr)[2], "model_type").empty(),
         "Explicit empty family overrides legacy model_type");

  output.str("");
  const CliContext table_context;
  const auto table_formatter = CreateFormatter(table_context);
  Expect(RunAsrConfigListModels(/*available=*/true, *table_formatter, table_context) == 0,
         "CLI available model list table must succeed");
  Expect(output.str().find("fixture-short") != std::string::npos, "Table includes humanized ID");
  Expect(output.str().find("transducer") != std::string::npos, "Table includes model_type");
  Expect(output.str().find("zh_en") != std::string::npos, "Table includes outer language");
  Expect(output.str().find("paraformer") != std::string::npos, "Table includes fallback type");
  Expect(errors.str().empty(), "Available model list must not report errors");
}

void ExpectSharedRejection(const LocalModelFixture& fixture) {
  const ModelManager models;
  const auto loaded = models.Load(fixture.id);
  Expect(!loaded.has_value(), "Invalid model must fail the shared loading checks");
  const CoreConfig config;
  LocalAsrProvider provider;
  provider.id = "local.fixture";
  provider.model = fixture.id;
  const auto context = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(!context.has_value(), "Daemon must reject the same model");
  Expect(context.error().find(loaded.error()) != std::string::npos,
         "Daemon retains the shared model diagnostic");
  Expect(context.error().find("Localized Local ASR") != std::string::npos,
         "Daemon retains localized provider context");

  std::ostringstream errors;
  auto* old_errors = std::cerr.rdbuf(errors.rdbuf());
  const auto restore_errors = vinput::MakeScopeExit([&]() { std::cerr.rdbuf(old_errors); });
  const CliContext cli_context;
  const auto formatter = CreateFormatter(cli_context);
  Expect(RunAsrConfigModelInfo(fixture.id, *formatter, cli_context) == 1,
         "CLI info must reject the same model");
  Expect(errors.str().find(loaded.error()) != std::string::npos,
         "CLI retains the shared model diagnostic");
  Expect(errors.str().find(fixture.id) != std::string::npos, "CLI retains model context");
  errors.str("");
  Expect(RunAsrConfigUseModel(fixture.id, *formatter, cli_context) == 1,
         "CLI model selection must reject the same model before changing configuration");
  Expect(errors.str().find(loaded.error()) != std::string::npos,
         "CLI selection uses the same model diagnostic");
}

void TestDaemonAndCliShareValidation() {
  const LocalModelFixture fixture;
  std::vector<glz::json_t> invalid_models(4, LocalModelFixture::Metadata());
  invalid_models[0]["family"] = "";
  invalid_models[1]["model"]["tokens"] = "missing-tokens.txt";
  invalid_models[2]["model"]["sense_voice"]["model"] = "missing-model.onnx";
  invalid_models[3]["model"]["sense_voice"]["model"] = "../../outside.onnx";
  for (const auto& metadata : invalid_models) {
    fixture.WriteMetadata(metadata);
    ExpectSharedRejection(fixture);
  }
}

glz::json_t TransducerMetadata(const std::string& backend, const std::string& family) {
  auto metadata = LocalModelFixture::Metadata();
  metadata["backend"] = backend;
  metadata["family"] = family;
  const glz::json_t roles(glz::json_t::object_t{
      {"encoder", "encoder.onnx"}, {"decoder", "decoder.onnx"}, {"joiner", "joiner.onnx"}});
  metadata["model"] = glz::json_t(glz::json_t::object_t{{"tokens", "tokens.txt"}, {family, roles}});
  return metadata;
}

LocalAsrProvider FixtureProvider(const LocalModelFixture& fixture) {
  LocalAsrProvider provider;
  provider.id = "local.fixture";
  provider.model = fixture.id;
  return provider;
}

void ExpectRuntimeRejection(const LocalModelFixture& fixture, const std::string& diagnostic) {
  const auto before = vinput::file::ReadTextFile(vinput::path::CoreConfigPath());
  Expect(before.has_value(), "Read configuration before runtime validation");
  const CoreConfig config;
  const auto context =
      vinput::daemon::asr::LoadLocalAsrModelContext(config, FixtureProvider(fixture));
  Expect(!context.has_value(), "Reject incomplete transducer before inference");
  Expect(context.error().find(diagnostic) != std::string::npos, "Report the rejected role");
  Expect(context.error().find("Localized Local ASR") != std::string::npos,
         "Retain localized provider context for runtime diagnostics");
  const auto after = vinput::file::ReadTextFile(vinput::path::CoreConfigPath());
  Expect(after.has_value() && *after == *before, "Runtime failure must not change configuration");
}

void ExpectPublicInspection(const LocalModelFixture& fixture) {
  const ModelManager models;
  Expect(models.Load(fixture.id).has_value(), "Public loading retains the permissive contract");
  const auto ids = models.ListModels();
  Expect(ids.size() == 1 && ids.front() == fixture.id, "Preserve model listing");
  const auto summaries = models.ListDetailed("");
  Expect(summaries.size() == 1 && summaries.front().state == ModelState::Installed,
         "Runtime requirements do not mark public metadata broken");

  CoreConfig config;
  config.asr.providers = {FixtureProvider(fixture)};
  Expect(vinput::asr::ApplySelection(config, fixture.id, models).has_value(),
         "Public selection must not require all runtime roles");
  Expect(std::get<LocalAsrProvider>(config.asr.providers.front()).model == fixture.id,
         "Keep selected model");

  std::ostringstream output;
  const std::ostringstream errors;
  auto* old_output = std::cout.rdbuf(output.rdbuf());
  auto* old_errors = std::cerr.rdbuf(errors.rdbuf());
  const auto restore_streams = vinput::MakeScopeExit([&]() {
    std::cout.rdbuf(old_output);
    std::cerr.rdbuf(old_errors);
  });
  const CliContext json_context{.json_output = true};
  const auto json_formatter = CreateFormatter(json_context);
  Expect(RunAsrConfigModelInfo(fixture.id, *json_formatter, json_context) == 0,
         "CLI metadata inspection remains permissive");
  glz::json_t info;
  Expect(!bool(glz::read_json(info, output.str())), "CLI metadata remains valid JSON");
  Expect(vinput::json::String(info, "machine_id") == fixture.id, "Preserve CLI model identity");
  output.str("");
  const CliContext table_context;
  const auto table_formatter = CreateFormatter(table_context);
  Expect(RunAsrConfigModelInfo(fixture.id, *table_formatter, table_context) == 0,
         "CLI table metadata inspection remains permissive");
  Expect(errors.str().empty(), "Public inspection must not emit runtime errors");
}

void TestTransducerRuntimeRoles() {
  const LocalModelFixture fixture;
  for (const auto* role : {"encoder", "decoder", "joiner"}) {
    Expect(vinput::file::AtomicWriteTextFile(fixture.dir / (std::string(role) + ".onnx"), "")
               .has_value(),
           "Create an empty regular weight fixture; no inference is performed");
  }
  std::filesystem::create_directory(fixture.dir / "role-dir");
  Expect(::mkfifo((fixture.dir / "role-fifo").c_str(), 0600) == 0, "Create a non-regular fixture");
  const std::vector<std::pair<std::string, std::string>> backends = {
      {"sherpa-offline", "transducer"},
      {"sherpa-offline", "nemo_transducer"},
      {"sherpa-streaming", "transducer"},
      {"", "transducer"},
      {"", "nemo_transducer"}};
  const std::vector<glz::json_t> wrong_types = {glz::json_t(),
                                                glz::json_t(false),
                                                glz::json_t(42),
                                                glz::json_t(""),
                                                glz::json_t(glz::json_t::array_t{}),
                                                glz::json_t(glz::json_t::object_t{})};
  for (const auto& [backend, family] : backends) {
    const auto metadata = TransducerMetadata(backend, family);
    fixture.WriteMetadata(metadata);
    const CoreConfig config;
    Expect(
        vinput::daemon::asr::LoadLocalAsrModelContext(config, FixtureProvider(fixture)).has_value(),
        "A complete trio passes without loading ONNX weights");
    for (const std::string role : {"encoder", "decoder", "joiner"}) {
      auto missing = metadata;
      missing["model"][family].get<glz::json_t::object_t>().erase(role);
      fixture.WriteMetadata(missing);
      std::string role_diagnostic = "missing required role: ";
      role_diagnostic += family;
      role_diagnostic += ".";
      role_diagnostic += role;
      ExpectRuntimeRejection(fixture, role_diagnostic);
      ExpectPublicInspection(fixture);
      for (const auto& value : wrong_types) {
        auto wrong = metadata;
        wrong["model"][family][role] = value;
        fixture.WriteMetadata(wrong);
        ExpectRuntimeRejection(fixture, role_diagnostic);
      }
      for (const auto& [path, diagnostic] : {std::pair{"missing.onnx", " file not found"},
                                             std::pair{"role-dir", " file is not a regular file"},
                                             std::pair{"role-fifo", " file is not a regular file"},
                                             std::pair{"../../outside.onnx", "out-of-bounds"}}) {
        auto invalid_path = metadata;
        invalid_path["model"][family][role] = path;
        fixture.WriteMetadata(invalid_path);
        const std::string error = std::string(diagnostic) == "out-of-bounds"
                                      ? "out-of-bounds file path for '" + role + "'"
                                      : role + diagnostic;
        ExpectRuntimeRejection(fixture, error);
      }
    }
    // A different family's weight cannot replace the required family object.
    auto borrowed = metadata;
    borrowed["model"][family] = 42;
    borrowed["model"]["sense_voice"] = glz::json_t(glz::json_t::object_t{{"model", "model.onnx"}});
    borrowed["model"]["telespeech_ctc"] = "model.onnx";
    fixture.WriteMetadata(borrowed);
    ExpectPublicInspection(fixture);
    ExpectRuntimeRejection(fixture, "missing required role: " + family + ".encoder");
  }
}

void TestTransducerUnreadableRoles() {
  const LocalModelFixture fixture;
  const auto denied = fixture.dir / "denied.onnx";
  Expect(vinput::file::AtomicWriteTextFile(denied, "").has_value(), "Create unreadable fixture");
  const auto permissions = std::filesystem::status(denied).permissions();
  const auto restore_permissions =
      vinput::MakeScopeExit([&]() { std::filesystem::permissions(denied, permissions); });
  std::filesystem::permissions(denied, std::filesystem::perms::none);
  if (std::ifstream(denied).is_open()) {
    std::printf("Skipping unreadable-role test: process bypasses file permissions.\n");
    return;
  }
  for (const auto& [backend, family] :
       {std::pair{"sherpa-offline", "transducer"}, std::pair{"sherpa-offline", "nemo_transducer"},
        std::pair{"sherpa-streaming", "transducer"}}) {
    for (const std::string role : {"encoder", "decoder", "joiner"}) {
      auto metadata = TransducerMetadata(backend, family);
      for (const auto* member : {"encoder", "decoder", "joiner"}) {
        metadata["model"][family][member] = "model.onnx";
      }
      metadata["model"][family][role] = "denied.onnx";
      fixture.WriteMetadata(metadata);
      ExpectRuntimeRejection(fixture, role + " file is not readable");
      ExpectPublicInspection(fixture);
    }
  }
}

void TestTransducerRoleReplacementUsesNonblockingOpen() {
  const LocalModelFixture fixture;
  // Real empty regular files exist so the role path is a normal file first.
  for (const auto* role : {"encoder", "decoder", "joiner"}) {
    Expect(vinput::file::AtomicWriteTextFile(fixture.dir / (std::string(role) + ".onnx"), "")
               .has_value(),
           "Create an empty regular weight fixture; no inference is performed");
  }
  fixture.WriteMetadata(TransducerMetadata("sherpa-offline", "transducer"));
  // Controlled replacement: the writerless FIFO now occupies the encoder role
  // path. A blocking O_RDONLY/ifstream open would hang forever here, so the
  // alarm guard turns that regression into an explicit failure instead.
  const auto fifo = fixture.dir / "role-replace-fifo";
  Expect(::mkfifo(fifo.c_str(), 0600) == 0, "Create a writerless FIFO for replacement");
  std::filesystem::remove(fixture.dir / "encoder.onnx");
  std::filesystem::rename(fifo, fixture.dir / "encoder.onnx");

  const CoreConfig config;
  alarm(3);
  const auto context =
      vinput::daemon::asr::LoadLocalAsrModelContext(config, FixtureProvider(fixture));
  alarm(0);
  Expect(!context.has_value(), "Reject a replaced role target before inference");
  Expect(context.error().find("encoder file is not a regular file") != std::string::npos,
         "Same-fd fstat rejects the replaced writerless FIFO without blocking");
}

void TestOtherRuntimeFamiliesKeepCompatibility() {
  const LocalModelFixture fixture;
  std::filesystem::create_directory(fixture.dir / "tokenizer");
  for (const auto& [backend, family] :
       {std::pair{"sherpa-offline", "funasr_nano"}, std::pair{"sherpa-offline", "qwen3_asr"},
        std::pair{"sherpa-offline", "moonshine"}, std::pair{"sherpa-offline", "paraformer"},
        std::pair{"sherpa-streaming", "paraformer"}, std::pair{"", "telespeech_ctc"}}) {
    auto metadata = LocalModelFixture::Metadata();
    metadata["backend"] = backend;
    metadata["family"] = family;
    glz::json_t assets(glz::json_t::object_t{});
    const std::string family_name = family;
    if (family_name == "funasr_nano" || family_name == "qwen3_asr") {
      assets["tokenizer"] = "tokenizer";
      assets[family_name == "funasr_nano" ? "encoder_adaptor" : "encoder"] = "model.onnx";
    } else if (family_name == "moonshine") {
      for (const auto* role : {"preprocessor", "encoder", "uncached_decoder", "cached_decoder"}) {
        assets[role] = "model.onnx";
      }
      assets["merged_decoder"] = "missing-optional.onnx";
    } else if (std::string(backend) == "sherpa-streaming") {
      assets["encoder"] = "model.onnx";
      assets["decoder"] = "model.onnx";
    } else {
      assets["model"] = "model.onnx";
    }
    metadata["model"] =
        glz::json_t(glz::json_t::object_t{{"tokens", "tokens.txt"}, {family, assets}});
    if (family_name == "telespeech_ctc") {
      metadata["model"]["telespeech_ctc"] = "model.onnx";
    }
    fixture.WriteMetadata(metadata);
    const CoreConfig config;
    Expect(
        vinput::daemon::asr::LoadLocalAsrModelContext(config, FixtureProvider(fixture)).has_value(),
        "Non-target family combinations retain runtime loading behavior");
    ExpectPublicInspection(fixture);
  }
}

void TestCliHotwordSuccessWithBrokenModel() {
  const auto bus_dir = vinput::file::ScopedTempDir::Create();
  Expect(bus_dir != nullptr, "Create isolated session-bus directory");
  const char* bus = std::getenv("DBUS_SESSION_BUS_ADDRESS");
  const bool had_bus = bus != nullptr;
  const std::string previous_bus = had_bus ? bus : "";
  const auto restore_bus = vinput::MakeScopeExit([&]() {
    if (had_bus) {
      setenv("DBUS_SESSION_BUS_ADDRESS", previous_bus.c_str(), 1);
    } else {
      unsetenv("DBUS_SESSION_BUS_ADDRESS");
    }
  });
  const std::string isolated_bus = "unix:path=" + (bus_dir->Path() / "absent-bus").string();
  Expect(setenv("DBUS_SESSION_BUS_ADDRESS", isolated_bus.c_str(), 1) == 0,
         "Prevent CLI tests from connecting to the user's daemon");
  const LocalModelFixture fixture;
  const auto metadata = fixture.dir / "vinput-model.json";
  std::filesystem::remove(metadata);
  std::filesystem::create_symlink(metadata.filename(), metadata);
  const auto hotwords = fixture.dir / "shared.txt";
  Expect(vinput::file::AtomicWriteTextFile(hotwords, "word\n").has_value(), "Write shared words");
  LocalAsrProvider provider;
  provider.id = "local.fixture";
  provider.model = fixture.id;
  CoreConfig config = LoadCoreConfig();
  config.asr.providers = {provider};
  config.asr.activeProvider = provider.id;
  Expect(SaveCoreConfig(config), "Configure a local provider with a broken model");

  const std::ostringstream output;
  std::ostringstream errors;
  auto* old_output = std::cout.rdbuf(output.rdbuf());
  auto* old_errors = std::cerr.rdbuf(errors.rdbuf());
  const auto restore_streams = vinput::MakeScopeExit([&]() {
    std::cout.rdbuf(old_output);
    std::cerr.rdbuf(old_errors);
  });
  const CliContext cli_context;
  const auto formatter = CreateFormatter(cli_context);
  Expect(RunAsrConfigSetHotword(hotwords.string(), *formatter, cli_context) == 0,
         "A successful set must not depend on model inspection");
  Expect(errors.str().find("failed to inspect model path") == std::string::npos,
         "CLI set does not inspect model metadata");

  const char* visual = std::getenv("VISUAL");
  const bool had_visual = visual != nullptr;
  const std::string previous_visual = had_visual ? visual : "";
  const auto restore_visual = vinput::MakeScopeExit([&]() {
    if (had_visual) {
      setenv("VISUAL", previous_visual.c_str(), 1);
    } else {
      unsetenv("VISUAL");
    }
  });
  setenv("VISUAL", "true", 1);
  errors.str("");
  Expect(RunAsrConfigEditHotword(*formatter, cli_context) == 0,
         "A successful editor must not depend on model inspection");
  Expect(errors.str().find("failed to inspect model path") == std::string::npos,
         "CLI edit does not inspect model metadata");
  Expect(errors.str().find("reload was skipped") != std::string::npos,
         "CLI edit requests the existing ASR reload entry and degrades to a warning offline");
  const auto unchanged = vinput::file::ReadTextFile(hotwords);
  Expect(unchanged.has_value() && *unchanged == "word\n", "No model-driven hotword rewrite");

  // An editor failure must not request a reload and must leave the file untouched.
  setenv("VISUAL", "false", 1);
  errors.str("");
  Expect(RunAsrConfigEditHotword(*formatter, cli_context) != 0,
         "An editor failure must report failure");
  Expect(errors.str().find("Editor exited with error") != std::string::npos,
         "Editor failure reports the editor error");
  Expect(errors.str().find("reload") == std::string::npos,
         "Editor failure must not request an ASR reload");
  const auto after_failure = vinput::file::ReadTextFile(hotwords);
  Expect(after_failure.has_value() && *after_failure == "word\n", "No rewrite on editor failure");
}

#if defined(__linux__)
struct InotifyOpenCloseCounts {
  int opens = 0;
  int closes = 0;
};

void AccumulateInotifyOpenClose(const char* buffer, std::ptrdiff_t size,
                                InotifyOpenCloseCounts& counts) {
  for (std::ptrdiff_t offset = 0; offset < size;) {
    struct inotify_event event{};
    std::memcpy(&event, buffer + offset, sizeof(event));
    counts.opens += (event.mask & IN_OPEN) != 0 ? 1 : 0;
    counts.closes += (event.mask & IN_CLOSE_NOWRITE) != 0 ? 1 : 0;
    offset += static_cast<std::ptrdiff_t>(sizeof(event) + event.len);
  }
}

InotifyOpenCloseCounts CountInotifyOpenCloseEvents(int inotify_fd) {
  alignas(struct inotify_event) char buffer[4096];
  InotifyOpenCloseCounts counts;
  for (;;) {
    const std::ptrdiff_t n = ::read(inotify_fd, buffer, sizeof(buffer));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      Expect(n == 0 || errno == EAGAIN || errno == EWOULDBLOCK, "Failed to read inotify events");
      return counts;
    }
    AccumulateInotifyOpenClose(buffer, n, counts);
  }
}
#endif

void TestDaemonStreamingTokenSnapshot() {
  const LocalModelFixture fixture;
  const CoreConfig config;
  LocalAsrProvider provider;
  provider.id = "local.fixture";
  provider.model = fixture.id;

  // Offline models keep the token file path and leave tokens_buf empty.
  const auto offline = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(offline.has_value(), "Offline model load must succeed");
  Expect(offline->tokens_buf.empty(), "Offline model must not populate tokens_buf");

  // Streaming models read tokens.txt once into tokens_buf, ignoring inline tokens_buf.
  glz::json_t streaming_meta;
  Expect(!bool(glz::read_json(streaming_meta, R"({
    "backend":"sherpa-streaming","runtime":"online","family":"transducer",
    "model":{"tokens":"tokens.txt","tokens_buf":"ignored 1\n",
             "transducer":{"encoder":"model.onnx","decoder":"model.onnx",
                           "joiner":"model.onnx"}}
  })")),
         "Parse streaming metadata");
  fixture.WriteMetadata(streaming_meta);
  Expect(vinput::file::AtomicWriteTextFile(fixture.dir / "tokens.txt", "<blk> 0\nhello 1\n")
             .has_value(),
         "Write initial streaming tokens");

#if defined(__linux__)
  const vinput::file::UniqueFd ifd(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
  Expect(ifd.IsValid(), "Initialize inotify fd");
  const int wd = ::inotify_add_watch(ifd.Get(), (fixture.dir / "vinput-model.json").c_str(),
                                     IN_OPEN | IN_CLOSE_NOWRITE);
  Expect(wd >= 0, "Watch vinput-model.json for single metadata parse");
#endif

  const auto loaded = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(loaded.has_value(), "Streaming model load must succeed");
  Expect(loaded->tokens_buf == "<blk> 0\nhello 1\n",
         "Daemon snapshot comes from tokens.txt, not inline tokens_buf");
#if defined(__linux__)
  const auto events = CountInotifyOpenCloseEvents(ifd.Get());
  Expect(events.opens == 1 && events.closes == 1,
         "Daemon must parse vinput-model.json only once (IN_OPEN/IN_CLOSE_NOWRITE balanced)");
#endif

  // Modifying or deleting tokens.txt on disk must not alter an existing snapshot.
  Expect(vinput::file::AtomicWriteTextFile(fixture.dir / "tokens.txt", "<blk> 0\nworld 1\n")
             .has_value(),
         "Overwrite streaming tokens");
  Expect(loaded->tokens_buf == "<blk> 0\nhello 1\n",
         "Existing snapshot must stay isolated from file updates");

  const auto reloaded = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(reloaded.has_value() && reloaded->tokens_buf == "<blk> 0\nworld 1\n",
         "Reloading must read updated tokens.txt");

  std::filesystem::remove(fixture.dir / "tokens.txt");
  Expect(loaded->tokens_buf == "<blk> 0\nhello 1\n",
         "Existing snapshot must survive tokens.txt deletion");
  const auto deleted = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(!deleted.has_value(), "Reloading after tokens.txt deletion must fail");
  Expect(deleted.error().find("Localized Local ASR") != std::string::npos,
         "Reload failure retains localized provider context");
}

void TestDaemonStreamingTokenEdgeCases() {
  const LocalModelFixture fixture;
  const CoreConfig config;
  LocalAsrProvider provider;
  provider.id = "local.fixture";
  provider.model = fixture.id;

  glz::json_t streaming_meta;
  Expect(!bool(glz::read_json(streaming_meta, R"({
    "backend":"sherpa-streaming","runtime":"online","family":"transducer",
    "model":{"tokens":"tokens.txt","transducer":{"encoder":"model.onnx",
             "decoder":"model.onnx","joiner":"model.onnx"}}
  })")),
         "Parse streaming metadata for edge-case checks");
  fixture.WriteMetadata(streaming_meta);
  const auto tokens_path = fixture.dir / "tokens.txt";

  // Empty tokens.txt must be rejected.
  Expect(vinput::file::AtomicWriteTextFile(tokens_path, "").has_value(), "Write empty tokens");
  auto res = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(!res.has_value(), "Daemon must reject empty streaming tokens");
  Expect(res.error().find("Localized Local ASR") != std::string::npos,
         "Empty tokens error retains localized provider context");

  // FIFO at tokens.txt must be rejected without blocking.
  std::filesystem::remove(tokens_path);
  Expect(::mkfifo(tokens_path.c_str(), 0600) == 0, "Create FIFO at tokens path");
  res = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(!res.has_value(), "Daemon must reject FIFO at streaming tokens path without blocking");
  Expect(res.error().find("Localized Local ASR") != std::string::npos,
         "FIFO rejection retains localized provider context");
  std::filesystem::remove(tokens_path);

  // Directory at tokens.txt must be rejected.
  std::filesystem::create_directory(tokens_path);
  res = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(!res.has_value(), "Daemon must reject directory at streaming tokens path");
  std::filesystem::remove(tokens_path);

  // Oversized sparse file (> 256 MiB) must be rejected without reading into memory.
  Expect(vinput::file::AtomicWriteTextFile(tokens_path, "a").has_value(), "Write seed tokens");
  std::filesystem::resize_file(tokens_path, vinput::asr::kMaxStreamingTokenFileBytes + 1);
  res = vinput::daemon::asr::LoadLocalAsrModelContext(config, provider);
  Expect(!res.has_value(), "Daemon must reject oversized streaming tokens");
  Expect(res.error().find("exceeds 256 MiB limit") != std::string::npos,
         "Oversized rejection reports 256 MiB limit");
}

} // namespace

int main() {
  TestDaemonConsumesLoadedMetadata();
  TestDaemonStreamingTokenSnapshot();
  TestDaemonStreamingTokenEdgeCases();
  TestCliModelInfoPreservesJsonAndTable();
  TestCliListModelsPreservesJsonAndTable();
  TestDaemonAndCliShareValidation();
  TestTransducerRuntimeRoles();
  TestTransducerUnreadableRoles();
  TestTransducerRoleReplacementUsesNonblockingOpen();
  TestOtherRuntimeFamiliesKeepCompatibility();
  TestCliHotwordSuccessWithBrokenModel();
  std::cout << "All local model loading tests passed.\n";
  return 0;
}
