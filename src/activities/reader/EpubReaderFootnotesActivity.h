#pragma once

#include <memory>
#include <string>
#include <vector>

#include <Epub/FootnoteEntry.h>

#include "activities/Activity.h"

// Minimal compatible activity for the name and constructor that
// EpubReaderActivity currently expects. The existing
// EpubReaderFootnoteSelectActivity has a different constructor signature.
// This stub exists so the firmware can compile; footnote selection
// behavior should be verified after the build succeeds.

struct FootnoteResult {
  std::string href;
};

class EpubReaderFootnotesActivity final : public Activity {
 public:
  EpubReaderFootnotesActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                              const std::vector<FootnoteEntry>& footnotes)
      : Activity("EpubReaderFootnotes", renderer, mappedInput), footnotes_(footnotes) {}

 private:
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

  std::vector<FootnoteEntry> footnotes_;
  int selected_ = 0;
};
