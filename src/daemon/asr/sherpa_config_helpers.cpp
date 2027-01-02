#include "daemon/asr/sherpa_config_helpers.h"

#include <fmt/printf.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/asr/hotword_utils.h"
#include "common/asr/model_manager.h"
#include "common/i18n.h"

namespace vinput::daemon::asr {

TransducerHotwordPreparation PrepareTransducerHotwords(const ModelInfo& info,
                                                       std::string_view configured_hotwords,
                                                       std::string_view inline_hotwords) {
  TransducerHotwordPreparation prep;
  if (!info.supports_hotwords || !vinput::asr::IsTransducerHotwordFamily(info.family)) {
    return prep;
  }

  const std::string_view selected =
      configured_hotwords.empty() ? info.File("hotwords_file") : configured_hotwords;
  if (!selected.empty()) {
    auto loaded = vinput::asr::LoadTransducerHotwordsForModel(info, std::string(selected));
    if (!loaded) {
      prep.warnings.push_back(std::move(loaded).error());
      prep.total_warnings = 1;
      prep.reset_biasing = true;
      return prep;
    }
    prep.hotwords = std::move(loaded->hotwords);
    prep.warnings = std::move(loaded->warnings);
    prep.total_warnings = loaded->total_warnings;
    prep.reset_biasing = !prep.warnings.empty();
    prep.enable_modified_beam_search = prep.warnings.empty() && !prep.hotwords.empty();
    return prep;
  }

  if (inline_hotwords.empty()) {
    return prep;
  }

  std::string error;
  if (!vinput::asr::ValidateTransducerHotwordAssets(info, &error)) {
    prep.warnings.push_back(std::move(error));
    prep.total_warnings = 1;
    prep.reset_biasing = true;
    return prep;
  }
  prep.use_inline_hotwords = true;
  prep.enable_modified_beam_search = true;
  return prep;
}

bool WarnIfHotwordsUnsupported(const ModelInfo& info, std::string_view configured_hotwords,
                               std::vector<std::string>& warnings) {
  if (configured_hotwords.empty() || info.supports_hotwords) {
    return false;
  }
  warnings.push_back(fmt::sprintf(
      _("model family '%s' does not support hotwords; recognition will continue without them"),
      info.family));
  return true;
}

} // namespace vinput::daemon::asr
