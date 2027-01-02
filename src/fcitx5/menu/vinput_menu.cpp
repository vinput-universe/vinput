#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fcitx-utils/dbus/message.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/i18n.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/keysymgen.h>
#include <fcitx/candidatelist.h>
#include <fcitx/event.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx/text.h>
#include <fcitx/userinterface.h>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/palette_core.h"
#include "common/frontend/palette_session.h"
#include "common/runtime/runtime_defaults.h"

#include "core/vinput.h"

namespace {

using vinput::frontend::PaletteBackendOps;
using vinput::frontend::PaletteContinueQuery;
using vinput::frontend::PaletteDone;
using vinput::frontend::PaletteError;
using vinput::frontend::PopLastUtf8Char;

constexpr auto kDeviceQueryClock = 1; // POSIX CLOCK_MONOTONIC

// fcitx::Key::digitSelection() was added in Fcitx5 5.0.20 (Ubuntu 22.04 ships 5.0.14).
int DigitSelection(const fcitx::Key& key) {
#if VINPUT_FCITX5_CORE_HAVE_DIGIT_SELECTION
  return key.digitSelection();
#else
  if (key.states() & fcitx::KeyStates({fcitx::KeyState::Ctrl_Alt_Shift, fcitx::KeyState::Super,
                                       fcitx::KeyState::Mod3})) {
    return -1;
  }
  const auto sym = key.sym();
  int digit = -1;
  if (sym >= FcitxKey_0 && sym <= FcitxKey_9) {
    digit = sym - FcitxKey_0;
  } else if (sym >= FcitxKey_KP_0 && sym <= FcitxKey_KP_9) {
    digit = sym - FcitxKey_KP_0;
  }
  return digit >= 0 ? (digit + 9) % 10 : -1;
#endif
}

std::string ResultMenuTitle(std::size_t count) {
  char buf[128];
  std::snprintf(buf, sizeof(buf), _("Choose Result (%zu)"), count);
  return buf;
}

std::string ResultCandidateComment(const vinput::result::Candidate& candidate) {
  if (candidate.source == vinput::result::kSourceRaw) {
    return _("Original");
  }
  if (candidate.source == vinput::result::kSourceAsr) {
    return _("Voice Command");
  }
  return {};
}

std::string DecoratePagedMenuTitle(const std::string& base_title,
                                   fcitx::CandidateList* candidate_list) {
  auto* pageable = candidate_list != nullptr ? candidate_list->toPageable() : nullptr;
  if (pageable == nullptr) {
    return base_title;
  }

  const int total_pages = pageable->totalPages();
  const int current_page = pageable->currentPage() + 1;
  if (total_pages <= 1) {
    return base_title;
  }

  char buf[64];
  std::snprintf(buf, sizeof(buf), " (%d/%d)", current_page, total_pages);
  return base_title + buf;
}

void SetMenuTitle(fcitx::InputContext* ic, const std::string& base_title,
                  fcitx::CandidateList* candidate_list) {
  if (ic == nullptr) {
    return;
  }

  const fcitx::Text title(DecoratePagedMenuTitle(base_title, candidate_list));
  ic->inputPanel().setAuxUp(title);
}

bool IsPureModifierKey(const fcitx::Key& key) {
  return key.normalize().isModifier();
}

bool HasNoModifiers(const fcitx::Key& key) {
  return key.normalize().states() == fcitx::KeyStates();
}

bool IsKeySym(const fcitx::Key& key, fcitx::KeySym sym) {
  const auto normalized = key.normalize();
  return normalized.sym() == sym && HasNoModifiers(normalized);
}

bool IsOneOfKeySyms(const fcitx::Key& key, std::initializer_list<fcitx::KeySym> syms) {
  return std::ranges::any_of(syms, [&](fcitx::KeySym sym) { return IsKeySym(key, sym); });
}

bool IsPagePrevKey(const fcitx::Key& key) {
  return IsOneOfKeySyms(key, {FcitxKey_Page_Up, FcitxKey_KP_Page_Up});
}

bool IsPageNextKey(const fcitx::Key& key) {
  return IsOneOfKeySyms(key, {FcitxKey_Page_Down, FcitxKey_KP_Page_Down});
}

bool IsEnterKey(const fcitx::Key& key) {
  return IsOneOfKeySyms(key, {FcitxKey_Return, FcitxKey_KP_Enter});
}

bool IsEscapeKey(const fcitx::Key& key) {
  return IsKeySym(key, FcitxKey_Escape);
}

bool IsBackspaceKey(const fcitx::Key& key) {
  return IsKeySym(key, FcitxKey_BackSpace);
}

bool IsUpKey(const fcitx::Key& key) {
  return IsKeySym(key, FcitxKey_Up);
}

bool IsDownKey(const fcitx::Key& key) {
  return IsKeySym(key, FcitxKey_Down);
}

bool IsPrintableMenuInput(const fcitx::Key& key) {
  if (IsEnterKey(key) || IsEscapeKey(key) || IsBackspaceKey(key) || IsUpKey(key) ||
      IsDownKey(key) || IsPagePrevKey(key) || IsPageNextKey(key) || IsPureModifierKey(key)) {
    return false;
  }

  if (DigitSelection(key) >= 0) {
    return false;
  }

  const auto normalized = key.normalize();
  if (normalized.states() != fcitx::KeyStates()) {
    return false;
  }

  const std::string utf8 = fcitx::Key::keySymToUTF8(normalized.sym());
  if (utf8.empty()) {
    return false;
  }

  return std::ranges::all_of(utf8, [](unsigned char ch) { return ch >= 0x20 && ch != 0x7f; });
}

int CandidateListFocusIndex(const fcitx::CandidateList* list, int page_size) {
  if (list == nullptr || list->empty()) {
    return -1;
  }
  int page = 0;
  if (const auto* pageable = list->toPageable();
      pageable != nullptr && pageable->currentPage() >= 0) {
    page = pageable->currentPage();
  }
  return (page * page_size) + std::max(list->cursorIndex(), 0);
}

void RestoreCandidateListFocus(fcitx::CommonCandidateList* candidate_list, int focused_index,
                               int page_size) {
  if (candidate_list == nullptr || page_size <= 0 || candidate_list->totalSize() <= 0) {
    return;
  }
  const int clamped = std::clamp(focused_index, 0, candidate_list->totalSize() - 1);
  if (auto* pageable = candidate_list->toPageable(); pageable != nullptr) {
    pageable->setPage(clamped / page_size);
  }
  candidate_list->setGlobalCursorIndex(clamped);
}

// Palette and result menus both render a vertical page with digit-selection keys.
std::unique_ptr<fcitx::CommonCandidateList> MakeVerticalDigitCandidateList(int page_size) {
  auto candidate_list = std::make_unique<fcitx::CommonCandidateList>();
  candidate_list->setPageSize(page_size);
  candidate_list->setSelectionKey(fcitx::Key::keyListFromString("1 2 3 4 5 6 7 8 9 0"));
  candidate_list->setLayoutHint(fcitx::CandidateLayoutHint::Vertical);
  candidate_list->setCursorPositionAfterPaging(fcitx::CursorPositionAfterPaging::ResetToFirst);
  return candidate_list;
}

bool ChangeCandidatePage(fcitx::InputContext* ic, const std::string& base_title, bool next_page) {
  if (ic == nullptr) {
    return false;
  }

  auto candidate_list = ic->inputPanel().candidateList();
  auto* pageable = candidate_list != nullptr ? candidate_list->toPageable() : nullptr;
  if (pageable == nullptr) {
    return false;
  }

  if (next_page) {
    if (!pageable->hasNext()) {
      return false;
    }
    pageable->next();
  } else {
    if (!pageable->hasPrev()) {
      return false;
    }
    pageable->prev();
  }

  SetMenuTitle(ic, base_title, candidate_list.get());
  ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
  return true;
}

// Palette and result menus render identical candidate words and differ only in
// which engine handler receives the selection, so the target is the parameter.
template <void (VinputEngine::*Select)(std::size_t, fcitx::InputContext*)>
class IndexedCandidateWord : public fcitx::CandidateWord {
public:
  IndexedCandidateWord(VinputEngine* engine, std::size_t index, const std::string& text,
                       const std::string& comment)
      : fcitx::CandidateWord(fcitx::Text(text)), engine_(engine), index_(index) {
    if (!comment.empty()) {
#ifdef VINPUT_FCITX5_CORE_HAVE_SET_COMMENT
      setComment(fcitx::Text(comment));
#else
      setText(fcitx::Text(text + "  " + comment));
#endif
    }
  }

  void select(fcitx::InputContext* inputContext) const override {
    (engine_->*Select)(index_, inputContext);
  }

private:
  VinputEngine* engine_;
  std::size_t index_;
};

using PaletteCandidateWord = IndexedCandidateWord<&VinputEngine::selectPaletteItem>;
using ResultCandidateWord = IndexedCandidateWord<&VinputEngine::selectResultCandidate>;

bool IsHandledPaletteMenuKey(const fcitx::Key& key, bool printable) {
  return IsPagePrevKey(key) || IsPageNextKey(key) || DigitSelection(key) >= 0 ||
         IsBackspaceKey(key) || IsUpKey(key) || IsDownKey(key) || IsEnterKey(key) ||
         IsEscapeKey(key) || IsPureModifierKey(key) || printable;
}

bool HandlePaletteQueryEditing(const fcitx::Key& key, bool printable, std::string* query) {
  if (query == nullptr) {
    return false;
  }
  if (IsEscapeKey(key)) {
    if (!query->empty()) {
      query->clear();
      return true;
    }
    return false;
  }
  if (IsBackspaceKey(key)) {
    if (!query->empty()) {
      PopLastUtf8Char(query);
      return true;
    }
    return false;
  }
  if (printable) {
    const std::string utf8 = fcitx::Key::keySymToUTF8(key.normalize().sym());
    query->append(utf8);
    return true;
  }
  return false;
}

template <typename UpPred, typename DownPred, typename EnterPred>
bool HandleIndexedCandidateAction(const fcitx::Key& key, fcitx::CandidateList* list,
                                  fcitx::InputContext* ic, UpPred is_up, DownPred is_down,
                                  EnterPred is_enter) {
  if (list == nullptr) {
    return false;
  }
  const int digit = DigitSelection(key);
  if (digit >= 0 && digit < list->size()) {
    list->candidate(digit).select(ic);
    return true;
  }
  auto* cursor_list = list->toCursorMovable();
  if (cursor_list != nullptr && is_up(key)) {
    cursor_list->prevCandidate();
    ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
    return true;
  }
  if (cursor_list != nullptr && is_down(key)) {
    cursor_list->nextCandidate();
    ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
    return true;
  }
  if (!is_enter(key) || list->empty()) {
    return false;
  }
  const int index = std::max(list->cursorIndex(), 0);
  if (index >= 0 && index < list->size()) {
    list->candidate(index).select(ic);
    return true;
  }
  return false;
}

bool HandlePaletteCandidateAction(const fcitx::Key& key, fcitx::CandidateList* list,
                                  fcitx::InputContext* ic) {
  return HandleIndexedCandidateAction(key, list, ic, IsUpKey, IsDownKey, IsEnterKey);
}

bool IsHandledResultMenuKey(const fcitx::Key& key, const std::vector<fcitx::Key>& prev_keys,
                            const std::vector<fcitx::Key>& next_keys) {
  return DigitSelection(key) >= 0 || key.checkKeyList(prev_keys) || key.checkKeyList(next_keys) ||
         key.check(FcitxKey_Up) || key.check(FcitxKey_Down) || key.check(FcitxKey_Return) ||
         key.check(FcitxKey_KP_Enter) || key.check(FcitxKey_Escape);
}

bool HandleResultCandidateAction(const fcitx::Key& key, fcitx::CandidateList* list,
                                 fcitx::InputContext* ic) {
  return HandleIndexedCandidateAction(
      key, list, ic, [](const fcitx::Key& k) { return k.check(FcitxKey_Up); },
      [](const fcitx::Key& k) { return k.check(FcitxKey_Down); },
      [](const fcitx::Key& k) { return k.check(FcitxKey_Return) || k.check(FcitxKey_KP_Enter); });
}

} // namespace

PaletteBackendOps VinputEngine::makePaletteBackendOps() {
  return PaletteBackendOps{
      .reload_asr =
          [this](std::string* err) {
            if (queryDaemonStatus().empty()) {
              return true;
            }
            return callReloadAsrBackend(err);
          },
      .start_client = [this](const std::string& id,
                             std::string* err) { return callStartClient(id, err); },
      .stop_client = [this](const std::string& id,
                            std::string* err) { return callStopClient(id, err); },
      .get_client_statuses =
          [this](std::vector<vinput::dbus::ClientStatus>* out) {
            return callGetClientStatuses(out);
          },
  };
}

bool VinputEngine::callStartClient(const std::string& client_id, std::string* error) {
  return callSyncRpc(vinput::dbus::kMethodStartClient, _("Failed to start client."), error,
                     &client_id);
}

bool VinputEngine::callStopClient(const std::string& client_id, std::string* error) {
  return callSyncRpc(vinput::dbus::kMethodStopClient, _("Failed to stop client."), error,
                     &client_id);
}

bool VinputEngine::callGetClientStatuses(std::vector<vinput::dbus::ClientStatus>* statuses) const {
  if (statuses == nullptr || bus_ == nullptr || !daemonSyncAllowed()) {
    return false;
  }
  auto msg =
      bus_->createMethodCall(vinput::dbus::kBusName, vinput::dbus::kObjectPath,
                             vinput::dbus::kInterface, vinput::dbus::kMethodGetClientStatuses);
  auto reply = msg.call(vinput::runtime::kDbusCallTimeoutUsec);
  if (!reply) {
    noteDaemonSyncFailure();
    return false;
  }
  if (reply.isError()) {
    return false;
  }
  clearDaemonSyncFailure();

  std::vector<fcitx::dbus::DBusStruct<std::string, bool, int64_t>> raw_list;
  reply >> raw_list;
  if (!reply) {
    return false;
  }

  statuses->clear();
  statuses->reserve(raw_list.size());
  for (const auto& item : raw_list) {
    statuses->push_back({
        .id = std::get<0>(item.data()),
        .running = std::get<1>(item.data()),
        .pid = std::get<2>(item.data()),
    });
  }
  return true;
}

int VinputEngine::currentPaletteFocusIndex() const {
  if (!palette_menu_visible_ || palette_menu_ic_ == nullptr) {
    return -1;
  }
  const auto list = palette_menu_ic_->inputPanel().candidateList();
  return CandidateListFocusIndex(list.get(), instance_->globalConfig().defaultPageSize());
}

int VinputEngine::reloadPaletteItems(int focused_index) {
  std::vector<vinput::dbus::ClientStatus> statuses;
  const bool has_statuses = callGetClientStatuses(&statuses);
  return palette_session_.ReloadPreservingFocus(has_statuses ? &statuses : nullptr, focused_index);
}

void VinputEngine::showPaletteMenu(fcitx::InputContext* ic, const std::string& initial_query) {
  if (ic == nullptr) {
    return;
  }

  palette_session_.SetQuery(initial_query);
  const int focus = reloadPaletteItems();
  palette_menu_ic_ = ic;
  palette_menu_visible_ = true;
  rebuildPaletteMenu(ic, focus);
}

void VinputEngine::requestDeviceSnapshot() {
  if ((device_query_event_ && device_query_event_->isEnabled()) ||
      !palette_session_.StartDeviceQueryIfNeeded()) {
    return;
  }
  device_query_event_.reset();
  const std::weak_ptr<bool> token = lifetime_token_;
  device_query_event_ = instance_->eventLoop().addTimeEvent(
      kDeviceQueryClock, fcitx::now(kDeviceQueryClock) + 50'000, 0,
      [this, token](auto* event, uint64_t) {
        if (token.expired()) {
          return false;
        }
        if (!palette_menu_visible_ || palette_menu_ic_ == nullptr) {
          event->setEnabled(false);
          palette_session_.CancelDeviceQuery();
          return false;
        }
        const auto poll = palette_session_.PollDeviceQuery(currentPaletteFocusIndex());
        switch (poll.status) {
        case vinput::frontend::DeviceQueryStatus::Pending:
          event->setNextInterval(50'000);
          event->setOneShot();
          return true;
        case vinput::frontend::DeviceQueryStatus::CompletedNoRedraw:
          event->setEnabled(false);
          return false;
        case vinput::frontend::DeviceQueryStatus::CompletedRefresh:
          event->setEnabled(false);
          rebuildPaletteMenu(palette_menu_ic_, poll.focus_index);
          return false;
        }
        return false;
      });
  device_query_event_->setOneShot();
}

void VinputEngine::rebuildPaletteMenu(fcitx::InputContext* ic, int focused_index) {
  if (ic == nullptr) {
    return;
  }

  const int page_size = instance_->globalConfig().defaultPageSize();
  auto candidate_list = MakeVerticalDigitCandidateList(page_size);

  const std::size_t count = palette_session_.VisibleCount();
  for (std::size_t i = 0; i < count; ++i) {
    const auto* item = palette_session_.VisibleItem(i);
    if (item != nullptr) {
      candidate_list->append<PaletteCandidateWord>(this, i, item->text, item->comment);
    }
  }
  const int target_focus =
      focused_index >= 0 ? focused_index : palette_session_.ActiveVisibleIndex();
  RestoreCandidateListFocus(candidate_list.get(), target_focus, page_size);

  requestDeviceSnapshot();
  SetMenuTitle(ic, palette_session_.MenuTitle(), candidate_list.get());
  ic->inputPanel().setCandidateList(std::move(candidate_list));
  ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
}

void VinputEngine::resetPaletteMenuState() {
  device_query_event_.reset();
  palette_menu_ic_ = nullptr;
  palette_menu_visible_ = false;
  palette_session_.Clear();
}

void VinputEngine::hidePaletteMenu() {
  auto* ic = palette_menu_ic_;
  const bool was_visible = palette_menu_visible_;
  resetPaletteMenuState();

  if (!was_visible || ic == nullptr) {
    return;
  }

  const fcitx::Text empty;
  ic->inputPanel().setAuxUp(empty);
  ic->inputPanel().setCandidateList({});
  ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
}

bool VinputEngine::handlePaletteMenuKeyEvent(fcitx::KeyEvent& keyEvent) {
  if (!palette_menu_visible_ || palette_menu_ic_ == nullptr) {
    return false;
  }

  // Pass menu toggle keys through to the dedicated hotkey handler so toggle-close works
  if (matchKeyListIndex(keyEvent.key(), menu_keys_, keyEvent.isRelease()) >= 0) {
    return false;
  }

  const bool printable = IsPrintableMenuInput(keyEvent.key());
  const bool handled = IsHandledPaletteMenuKey(keyEvent.key(), printable);
  if (keyEvent.isRelease()) {
    if (handled) {
      keyEvent.filterAndAccept();
      return true;
    }
    return false;
  }

  if (!handled) {
    hidePaletteMenu();
    return false;
  }

  if (IsPureModifierKey(keyEvent.key())) {
    keyEvent.filterAndAccept();
    return true;
  }

  std::string next_query = palette_session_.Query();
  if (HandlePaletteQueryEditing(keyEvent.key(), printable, &next_query)) {
    palette_session_.SetQuery(std::move(next_query));
    rebuildPaletteMenu(palette_menu_ic_);
    keyEvent.filterAndAccept();
    return true;
  }

  if (IsEscapeKey(keyEvent.key()) || IsBackspaceKey(keyEvent.key())) {
    hidePaletteMenu();
    keyEvent.filterAndAccept();
    return true;
  }

  if (IsPagePrevKey(keyEvent.key()) || IsPageNextKey(keyEvent.key())) {
    ChangeCandidatePage(palette_menu_ic_, palette_session_.MenuTitle(),
                        IsPageNextKey(keyEvent.key()));
    keyEvent.filterAndAccept();
    return true;
  }

  auto candidate_list = palette_menu_ic_->inputPanel().candidateList();
  if (HandlePaletteCandidateAction(keyEvent.key(), candidate_list.get(), palette_menu_ic_)) {
    keyEvent.filterAndAccept();
    return true;
  }

  hidePaletteMenu();
  return false;
}

void VinputEngine::selectPaletteItem(std::size_t index, fcitx::InputContext* ic) {
  if (index >= palette_session_.VisibleCount()) {
    hidePaletteMenu();
    return;
  }

  const auto outcome = palette_session_.ExecuteVisible(index, makePaletteBackendOps());
  if (const auto* cont = std::get_if<PaletteContinueQuery>(&outcome)) {
    palette_session_.SetQuery(cont->next_query);
    int focus = -1;
    if (cont->next_query == "/proc ") {
      focus = reloadPaletteItems();
    }
    rebuildPaletteMenu(palette_menu_ic_ != nullptr ? palette_menu_ic_ : ic, focus);
    return;
  }

  hidePaletteMenu();
  if (const auto* done = std::get_if<PaletteDone>(&outcome)) {
    if (!done->updated_scene.empty()) {
      active_scene_id_ = done->updated_scene;
    }
    if (!done->message.empty()) {
      notifyInfo(done->message);
    }
    return;
  }
  if (const auto* err = std::get_if<PaletteError>(&outcome);
      err != nullptr && !err->message.empty()) {
    notifyError(err->message);
  }
}

void VinputEngine::showResultMenu(fcitx::InputContext* ic, const vinput::result::Payload& payload) {
  if (ic == nullptr || payload.candidates.empty()) {
    return;
  }

  hidePaletteMenu();
  result_menu_ic_ = ic;
  result_menu_visible_ = true;
  result_candidates_ = payload.candidates;

  auto candidate_list = MakeVerticalDigitCandidateList(instance_->globalConfig().defaultPageSize());

  for (std::size_t i = 0; i < result_candidates_.size(); ++i) {
    const auto& candidate = result_candidates_[i];
    candidate_list->append<ResultCandidateWord>(this, i, candidate.text,
                                                ResultCandidateComment(candidate));
  }

  SetMenuTitle(ic, ResultMenuTitle(result_candidates_.size()), candidate_list.get());
  ic->inputPanel().setCandidateList(std::move(candidate_list));
  ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
}

void VinputEngine::resetResultMenuState() {
  result_menu_ic_ = nullptr;
  result_menu_visible_ = false;
  result_candidates_.clear();
}

void VinputEngine::hideResultMenu() {
  auto* ic = result_menu_ic_;
  const bool was_visible = result_menu_visible_;
  resetResultMenuState();

  if (!was_visible || ic == nullptr) {
    return;
  }

  const fcitx::Text empty;
  ic->inputPanel().setAuxUp(empty);
  ic->inputPanel().setCandidateList({});
  ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
}

bool VinputEngine::handleResultMenuKeyEvent(fcitx::KeyEvent& keyEvent) {
  if (!result_menu_visible_ || result_menu_ic_ == nullptr) {
    return false;
  }

  const bool handled = IsHandledResultMenuKey(keyEvent.key(), page_prev_keys_, page_next_keys_);
  if (keyEvent.isRelease()) {
    if (handled) {
      keyEvent.filterAndAccept();
      return true;
    }
    return false;
  }

  if (keyEvent.key().check(FcitxKey_Escape)) {
    hideResultMenu();
    keyEvent.filterAndAccept();
    return true;
  }

  auto candidate_list = result_menu_ic_->inputPanel().candidateList();
  if (candidate_list == nullptr || candidate_list->empty() || result_candidates_.empty()) {
    hideResultMenu();
    return false;
  }

  if (keyEvent.key().checkKeyList(page_prev_keys_) ||
      keyEvent.key().checkKeyList(page_next_keys_)) {
    ChangeCandidatePage(result_menu_ic_, ResultMenuTitle(result_candidates_.size()),
                        keyEvent.key().checkKeyList(page_next_keys_));
    keyEvent.filterAndAccept();
    return true;
  }

  if (HandleResultCandidateAction(keyEvent.key(), candidate_list.get(), result_menu_ic_)) {
    keyEvent.filterAndAccept();
    return true;
  }

  hideResultMenu();
  return false;
}

void VinputEngine::selectResultCandidate(std::size_t index, fcitx::InputContext* ic) {
  if (index >= result_candidates_.size() || ic == nullptr) {
    hideResultMenu();
    return;
  }

  const auto chosen = result_candidates_[index];
  hideResultMenu();

  if (chosen.source == vinput::result::kSourceLlm) {
    appendContextEntry(chosen.text, "llm", ic);
  }
  suppressNextCommitContext(chosen.text);
  ic->commitString(chosen.text);
}
