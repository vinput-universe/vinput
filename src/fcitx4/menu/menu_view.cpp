#include "fcitx4/menu/menu_view.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcitx-config/hotkey.h>
#include <fcitx/candidate.h>
#include <fcitx/ui.h>
#include <fmt/printf.h>
#include <string>
#include <utility>
#include <variant>

#include "common/frontend/palette_core.h"
#include "common/frontend/palette_session.h"
#include "common/i18n.h"

#include "fcitx4/config/fcitx4_config.h"
#include "fcitx4/core/vinput_module.h"

namespace vinput::fcitx4 {

namespace {

using vinput::frontend::AppendCodepointUtf8;
using vinput::frontend::PaletteBackendOps;
using vinput::frontend::PaletteContinueQuery;
using vinput::frontend::PaletteDone;
using vinput::frontend::PaletteError;
using vinput::frontend::PaletteKind;

constexpr int kMenuPageSize = 9;

std::size_t ParseIndexPriv(const void* priv, std::size_t limit) {
  if (!priv) {
    return limit;
  }
  char* end = nullptr;
  const unsigned long idx = std::strtoul(static_cast<const char*>(priv), &end, 10);
  if (!end || *end != '\0' || idx >= limit) {
    return limit;
  }
  return static_cast<std::size_t>(idx);
}

PaletteBackendOps MakeBackendOps(DbusClient* dbus) {
  PaletteBackendOps ops;
  if (!dbus) {
    return ops;
  }
  ops.reload_asr = [dbus](std::string* err) { return dbus->ReloadAsrBackend(err); };
  ops.start_client = [dbus](const std::string& id, std::string* err) {
    return dbus->StartClient(id, err);
  };
  ops.stop_client = [dbus](const std::string& id, std::string* err) {
    return dbus->StopClient(id, err);
  };
  ops.get_client_statuses = [dbus](std::vector<vinput::dbus::ClientStatus>* out) {
    return dbus->GetClientStatuses(out);
  };
  return ops;
}

FcitxCandidateWordList* PrepareVerticalCandidateList(FcitxInstance* instance) {
  FcitxInstanceCleanInputWindow(instance);
  FcitxInputState* input = FcitxInstanceGetInputState(instance);
  FcitxCandidateWordList* cand_list = FcitxInputStateGetCandidateList(input);
  FcitxCandidateWordSetLayoutHint(cand_list, CLH_Vertical);
  FcitxCandidateWordSetPageSize(cand_list, kMenuPageSize);
  FcitxCandidateWordSetChooseAndModifier(cand_list, DIGIT_STR_CHOOSE, FcitxKeyState_None);
  FcitxCandidateWordSetOverrideDefaultHighlight(cand_list, false);
  return cand_list;
}

void AppendCandidateWord(FcitxCandidateWordList* cand_list, VinputModule* mod, std::size_t index,
                         const std::string& text, const std::string& extra, bool highlight,
                         FcitxCandidateWordCommitCallback cb) {
  FcitxCandidateWord word{};
  word.strWord = strdup(text.c_str());
  word.strExtra = extra.empty() ? nullptr : strdup(("  " + extra).c_str());
  word.callback = cb;
  word.wordType = highlight ? MSG_FIRSTCAND : MSG_OTHER;
  word.extraType = MSG_TIPS;
  word.owner = mod;
  const std::string idx_str = std::to_string(index);
  word.priv = strdup(idx_str.c_str());
  FcitxCandidateWordAppend(cand_list, &word);
}

void SetAuxUpTitle(FcitxInstance* instance, const std::string& title) {
  FcitxInputState* input = FcitxInstanceGetInputState(instance);
  FcitxMessages* aux_up = FcitxInputStateGetAuxUp(input);
  const char* raw = title.c_str();
  FcitxMessagesAddMessageVStringAtLast(aux_up, MSG_TIPS, 1, &raw);
}

INPUT_RETURN_VALUE OnPaletteCandidateCommit(void* arg, FcitxCandidateWord* cand_word) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (!mod || !cand_word) {
    return IRV_DO_NOTHING;
  }
  const std::size_t idx = ParseIndexPriv(cand_word->priv, mod->palette.VisibleCount());
  if (idx >= mod->palette.VisibleCount()) {
    return IRV_DO_NOTHING;
  }
  const auto outcome = mod->palette.ExecuteVisible(idx, MakeBackendOps(mod->dbus_client.get()));
  if (const auto* cont = std::get_if<PaletteContinueQuery>(&outcome)) {
    mod->palette.SetQuery(cont->next_query);
    RebuildPaletteMenu(mod);
    return IRV_FLAG_UPDATE_INPUT_WINDOW;
  }
  if (const auto* done = std::get_if<PaletteDone>(&outcome)) {
    if (!done->updated_scene.empty()) {
      mod->active_scene = done->updated_scene;
    }
    CloseMenu(mod);
    return IRV_DO_NOTHING;
  }
  const auto* err = std::get_if<PaletteError>(&outcome);
  CloseMenu(mod);
  if (err && !err->message.empty()) {
    UpdatePreedit(mod->instance, err->message);
  }
  return IRV_DO_NOTHING;
}

INPUT_RETURN_VALUE OnResultCandidateCommit(void* arg, FcitxCandidateWord* cand_word) {
  auto* mod = static_cast<VinputModule*>(arg);
  if (!mod || !cand_word) {
    return IRV_DO_NOTHING;
  }
  const std::size_t idx = ParseIndexPriv(cand_word->priv, mod->result_candidates.size());
  if (idx >= mod->result_candidates.size()) {
    return IRV_DO_NOTHING;
  }
  const std::string chosen_text = mod->result_candidates[idx].text;
  CloseMenu(mod);
  CommitText(mod->instance, chosen_text);
  return IRV_DO_NOTHING;
}

void MoveMenuCursor(FcitxCandidateWordList* cand_list, bool forward) {
  FcitxCandidateWord* current = FcitxCandidateWordGetFocus(cand_list, true);
  FcitxCandidateWord* next = forward ? FcitxCandidateWordGetNext(cand_list, current)
                                     : FcitxCandidateWordGetPrev(cand_list, current);
  if (!next) {
    next = forward ? FcitxCandidateWordGetFirst(cand_list) : FcitxCandidateWordGetLast(cand_list);
  }
  if (next) {
    FcitxCandidateWordSetType(next, MSG_FIRSTCAND);
    FcitxCandidateWordSetFocus(cand_list, FcitxCandidateWordGetIndex(cand_list, next));
  }
}

void FlipMenuPage(FcitxCandidateWordList* cand_list, bool next_page) {
  const boolean moved =
      next_page ? FcitxCandidateWordGoNextPage(cand_list) : FcitxCandidateWordGoPrevPage(cand_list);
  if (!moved) {
    return;
  }
  (void)FcitxCandidateWordGetFocus(cand_list, true);
  FcitxCandidateWord* first = FcitxCandidateWordGetCurrentWindow(cand_list);
  if (first) {
    FcitxCandidateWordSetType(first, MSG_FIRSTCAND);
  }
}

bool HandlePaletteTextKey(VinputModule* mod, FcitxKeySym sym, unsigned int state) {
  if (sym == FcitxKey_BackSpace) {
    if (!mod->palette.Query().empty()) {
      std::string next = mod->palette.Query();
      vinput::frontend::PopLastUtf8Char(&next);
      mod->palette.SetQuery(std::move(next));
      RebuildPaletteMenu(mod);
    }
    return true;
  }
  const unsigned int mods = state & (FcitxKeyState_Ctrl | FcitxKeyState_Alt | FcitxKeyState_Super);
  if (mods != 0 || IsModifierKeySym(sym)) {
    return false;
  }
  const std::uint32_t cp = FcitxKeySymToUnicode(sym);
  if (cp < 0x20U || cp == 0x7FU) {
    return false;
  }
  std::string next = mod->palette.Query();
  AppendCodepointUtf8(cp, &next);
  mod->palette.SetQuery(std::move(next));
  RebuildPaletteMenu(mod);
  return true;
}

boolean HandleMenuNavKey(VinputModule* mod, FcitxCandidateWordList* cand_list, FcitxKeySym sym,
                         unsigned int state, INPUT_RETURN_VALUE* ret_val) {
  if (sym == FcitxKey_Up || sym == FcitxKey_Down) {
    MoveMenuCursor(cand_list, sym == FcitxKey_Down);
    *ret_val = IRV_FLAG_UPDATE_INPUT_WINDOW;
    return true;
  }
  if (MatchesHotkey(sym, state, mod->config.page_prev_key, false) ||
      MatchesHotkey(sym, state, mod->config.page_next_key, false)) {
    FlipMenuPage(cand_list, MatchesHotkey(sym, state, mod->config.page_next_key, false));
    *ret_val = IRV_FLAG_UPDATE_INPUT_WINDOW;
    return true;
  }
  if (sym == FcitxKey_Return || sym == FcitxKey_KP_Enter) {
    FcitxCandidateWord* focused = FcitxCandidateWordGetFocus(cand_list, false);
    if (focused) {
      *ret_val = FcitxCandidateWordChooseByTotalIndex(
          cand_list, FcitxCandidateWordGetIndex(cand_list, focused));
    }
    return true;
  }
  const int chosen = FcitxCandidateWordCheckChooseKey(cand_list, sym, state);
  if (chosen >= 0) {
    *ret_val = FcitxCandidateWordChooseByIndex(cand_list, chosen);
    return true;
  }
  return false;
}

struct FocusIdentity {
  PaletteKind kind = PaletteKind::Scene;
  std::string id;
};

int CurrentMenuFocusIndex(FcitxInstance* instance) {
  FcitxInputState* input = FcitxInstanceGetInputState(instance);
  if (!input) {
    return -1;
  }
  FcitxCandidateWordList* cand_list = FcitxInputStateGetCandidateList(input);
  FcitxCandidateWord* focused = cand_list ? FcitxCandidateWordGetFocus(cand_list, false) : nullptr;
  return focused ? FcitxCandidateWordGetIndex(cand_list, focused) : -1;
}

void RebuildPaletteMenuWithFocus(VinputModule* mod, int fallback_focus,
                                 const FocusIdentity* target_identity) {
  if (!mod) {
    return;
  }
  FcitxCandidateWordList* cand_list = PrepareVerticalCandidateList(mod->instance);
  const std::size_t count = mod->palette.VisibleCount();
  int focus_index = mod->palette.ActiveVisibleIndex();
  if (count > 0) {
    const int matched =
        target_identity != nullptr
            ? mod->palette.FindVisibleIndex(target_identity->kind, target_identity->id)
            : -1;
    if (matched >= 0) {
      focus_index = matched;
    } else if (fallback_focus >= 0) {
      focus_index = std::min(fallback_focus, static_cast<int>(count - 1));
    }
  }

  for (std::size_t i = 0; i < count; ++i) {
    const auto* item = mod->palette.VisibleItem(i);
    if (!item) {
      continue;
    }
    AppendCandidateWord(cand_list, mod, i, item->text, item->comment,
                        static_cast<int>(i) == focus_index, OnPaletteCandidateCommit);
  }
  if (count > 0) {
    FcitxCandidateWordSetFocus(cand_list, focus_index);
  }

  std::string title = mod->palette.MenuTitle();
  if (!mod->palette.Query().empty()) {
    title += " [" + mod->palette.Query() + "]";
  }
  SetAuxUpTitle(mod->instance, title);
  mod->menu_mode = MenuMode::Palette;
  FcitxUIUpdateInputWindow(mod->instance);
}

} // namespace

namespace {

void OnDeviceQueryTimeout(void* arg) {
  auto* mod = static_cast<VinputModule*>(arg);
  mod->device_query_timeout_id = 0;
  if (mod->menu_mode != MenuMode::Palette) {
    mod->device_query.Cancel();
    return;
  }
  if (auto devices = mod->device_query.Poll()) {
    const int focus =
        mod->palette.UpdateDevices(std::move(*devices), CurrentMenuFocusIndex(mod->instance));
    RebuildPaletteMenuWithFocus(mod, focus, nullptr);
  } else {
    mod->device_query_timeout_id =
        FcitxInstanceAddTimeout(mod->instance, 50, OnDeviceQueryTimeout, mod);
  }
}

void RequestDeviceSnapshot(VinputModule* mod) {
  if (mod->palette.IsDeviceQuery() && !mod->palette.HasDeviceSnapshot() &&
      mod->device_query_timeout_id == 0 && mod->device_query.Start()) {
    mod->device_query_timeout_id =
        FcitxInstanceAddTimeout(mod->instance, 50, OnDeviceQueryTimeout, mod);
  }
}

} // namespace

void CloseMenu(VinputModule* mod) {
  if (!mod || mod->menu_mode == MenuMode::None) {
    return;
  }
  mod->menu_mode = MenuMode::None;
  mod->menu_key_pending = false;
  if (mod->device_query_timeout_id != 0) {
    FcitxInstanceRemoveTimeoutById(mod->instance, mod->device_query_timeout_id);
    mod->device_query_timeout_id = 0;
  }
  mod->device_query.Cancel();
  mod->palette.Clear();
  mod->result_candidates.clear();
  FcitxInstanceCleanInputWindow(mod->instance);
  FcitxUIUpdateInputWindow(mod->instance);
}

void RebuildPaletteMenu(VinputModule* mod, bool preserve_focus) {
  if (!mod) {
    return;
  }
  const int prev_focus = preserve_focus ? CurrentMenuFocusIndex(mod->instance) : -1;
  RebuildPaletteMenuWithFocus(mod, prev_focus, nullptr);
  RequestDeviceSnapshot(mod);
}

void OpenPaletteMenu(VinputModule* mod) {
  if (!mod) {
    return;
  }
  mod->palette.SetQuery({});
  mod->palette.Reload(nullptr);
  RebuildPaletteMenu(mod, false);
  if (mod->dbus_client) {
    mod->dbus_client->QueryClientStatuses();
  }
}

void HandleClientStatuses(VinputModule* mod,
                          const std::vector<vinput::dbus::ClientStatus>& statuses) {
  if (!mod || mod->menu_mode != MenuMode::Palette) {
    return;
  }
  const int prev_focus = CurrentMenuFocusIndex(mod->instance);
  FocusIdentity target{};
  bool has_target = false;
  if (prev_focus >= 0) {
    if (const auto* item = mod->palette.VisibleItem(static_cast<std::size_t>(prev_focus))) {
      target = {.kind = item->kind, .id = item->id};
      has_target = true;
    }
  }
  mod->palette.Reload(&statuses);
  RebuildPaletteMenuWithFocus(mod, prev_focus, has_target ? &target : nullptr);
}

void OpenResultMenu(VinputModule* mod, const vinput::result::Payload& payload) {
  if (!mod) {
    return;
  }
  CloseMenu(mod);
  mod->result_candidates = payload.candidates;
  FcitxCandidateWordList* cand_list = PrepareVerticalCandidateList(mod->instance);
  for (std::size_t i = 0; i < mod->result_candidates.size(); ++i) {
    const auto& cand = mod->result_candidates[i];
    std::string extra;
    if (cand.source == vinput::result::kSourceRaw) {
      extra = _("Original");
    } else if (cand.source == vinput::result::kSourceAsr) {
      extra = _("Voice Command");
    }
    AppendCandidateWord(cand_list, mod, i, cand.text, extra, i == 0, OnResultCandidateCommit);
  }
  FcitxCandidateWordSetFocus(cand_list, 0);

  SetAuxUpTitle(mod->instance,
                fmt::sprintf(_("Choose Result (%zu)"), mod->result_candidates.size()));
  mod->menu_mode = MenuMode::Result;
  FcitxUIUpdateInputWindow(mod->instance);
}

boolean HandleMenuKey(VinputModule* mod, FcitxKeySym sym, unsigned int state,
                      INPUT_RETURN_VALUE* ret_val) {
  FcitxInputState* input = FcitxInstanceGetInputState(mod->instance);
  FcitxCandidateWordList* cand_list = FcitxInputStateGetCandidateList(input);
  *ret_val = IRV_DO_NOTHING;

  if (MatchesHotkey(sym, state, mod->config.menu_key, false)) {
    if (IsPureModifierPress(sym, state)) {
      mod->menu_key_pending = true;
      return false;
    }
    CloseMenu(mod);
    return true;
  }
  mod->menu_key_pending = false;

  if (sym == FcitxKey_Escape) {
    if (mod->menu_mode == MenuMode::Palette && !mod->palette.Query().empty()) {
      mod->palette.SetQuery({});
      RebuildPaletteMenu(mod);
      return true;
    }
    CloseMenu(mod);
    return true;
  }
  if (HandleMenuNavKey(mod, cand_list, sym, state, ret_val)) {
    return true;
  }
  if (mod->menu_mode == MenuMode::Palette) {
    HandlePaletteTextKey(mod, sym, state);
  }
  return true;
}

} // namespace vinput::fcitx4
