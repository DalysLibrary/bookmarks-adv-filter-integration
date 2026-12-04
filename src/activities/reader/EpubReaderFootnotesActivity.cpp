#include "EpubReaderFootnotesActivity.h"

#include "MappedInputManager.h"

void EpubReaderFootnotesActivity::onEnter() {
  Activity::onEnter();
  requestUpdate();
}

void EpubReaderFootnotesActivity::loop() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return;
  }

  if (footnotes_.empty()) return;

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    ActivityResult result;
    result.data = FootnoteResult{footnotes_[selected_].href};
    setResult(std::move(result));
    finish();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
      mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    if (selected_ + 1 < static_cast<int>(footnotes_.size())) {
      selected_++;
      requestUpdate();
    }
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
             mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    if (selected_ > 0) {
      selected_--;
      requestUpdate();
    }
  }
}

void EpubReaderFootnotesActivity::render(RenderLock&&) {
  // Intentionally minimal. The real footnote selection UI is
  // EpubReaderFootnoteSelectActivity. This stub only exists so the
  // current call sites in EpubReaderActivity compile.
}
