#include "Ao3EndOfBookActivity.h"

#include <cstdint>
#include <string>
#include <variant>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "I18n.h"
#include "ReaderUtils.h"
#include "EpubReaderUtils.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "HalStorage.h"

#include "Ao3Librarian.h"
#include "Ao3LibraryQuery.h"
#include "BookStatus.h"
#include "Ao3MarkedForLaterStore.h"
#include "Ao3NewChaptersStore.h"
#include "Ao3WipsStore.h"
#include "activities/network/AO3SyncActivity.h"
#include "Ao3EndOfBookSeriesActivity.h"
#include "../home/Ao3LibraryActivity.h"
#include "activities/Ao3PageQrActivity.h"
#include "activities/Ao3ArchiveHelper.h"
#include "Ao3Paths.h"
#include "activities/util/ConfirmationActivity.h"

#include <FreeInkUIIcon.h>
#include "components/icons/ao3EndOfBookIcons32.h"
#include "components/icons/finished.h"

namespace fui = freeink::ui;

namespace {
const freeink::Icon icon_mark_finished_32 = {32, 32, 16, FinishedIcon};

inline uint32_t fnv1a_local(const char* text) {
  uint32_t hash = 2166136261u;
  while (*text) {
    hash ^= static_cast<uint8_t>(*text++);
    hash *= 16777619u;
  }
  return hash;
}

// Action button geometry. Width is not fixed: it is derived from the widest
// label (icon column + text gap + label + right padding), capped to the screen.
constexpr int16_t BUTTON_HEIGHT = 48;
constexpr int16_t BUTTON_GAP = 14;        // between buttons
constexpr int16_t BUTTON_ICON_SIZE = 32;
constexpr int16_t BUTTON_ICON_PAD = 12;   // left edge -> icon
constexpr int16_t BUTTON_TEXT_GAP = 12;   // icon -> label
constexpr int16_t BUTTON_RIGHT_PAD = 20;  // label -> right edge
constexpr uint8_t BUTTON_RADIUS = 4;

// Screen layout. TITLE_TOP_REF is measured on a REF_SCREEN_HEIGHT screen and
// scaled linearly on other panels.
constexpr unsigned long BACK_LONG_PRESS_MS = 1000;  // hold Back -> library / file browser
constexpr int TITLE_TOP_REF = 55;
constexpr int REF_SCREEN_HEIGHT = 800;
constexpr int16_t TEXT_SIDE_MARGIN = 30;  // title / series / author / status
constexpr int16_t AUTHOR_GAP = 15;   // series (or title) -> author

// Fits text into at most two wrapped lines. When it overflows, the text is cut
// on a UTF-8 boundary and ".." is appended. Measuring uses maxLines = 3 so an
// overflow shows up as a third line instead of being silently ellipsized.
std::string fitTwoLines(const fui::DrawTarget& target, const std::string& text, fui::TextStyle style,
                        int16_t width) {
  style.maxLines = 3;
  const int16_t maxHeight = static_cast<int16_t>(2 * target.lineHeight(style.font));
  auto fits = [&](const std::string& candidate) {
    return fui::measureWrappedText(target, candidate.c_str(), style, width).height <= maxHeight;
  };
  if (fits(text)) return text;

  auto build = [&](size_t length) {
    size_t cut = length;
    while (cut > 0 && (static_cast<uint8_t>(text[cut]) & 0xC0) == 0x80) --cut;  // stay on a character start
    std::string candidate = text.substr(0, cut);
    while (!candidate.empty() && candidate.back() == ' ') candidate.pop_back();
    candidate += "..";
    return candidate;
  };

  size_t lo = 0;
  size_t hi = text.size();
  while (lo < hi) {  // largest prefix that still fits together with ".."
    const size_t mid = (lo + hi + 1) / 2;
    if (fits(build(mid))) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  return build(lo);
}
} // namespace

// ---------------------------------------------------------------------------
//  Constructor & Setup
// ---------------------------------------------------------------------------

Ao3EndOfBookActivity::Ao3EndOfBookActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                           std::string bookPath, bool isCompleted,
                                           std::string seriesName, int seriesPart,
                                           std::string ao3WorkId, std::string ao3UpdateDate,
                                           int spineCountBeforeDownload, bool hadAfterword,
                                           int ao3LibraryReturnIndex,
                                           std::string bookTitle, std::string bookAuthor,
                                           int dashboardReturnTab, int dashboardReturnIndex)
    : UiListActivity("Ao3EndOfBook", renderer, mappedInput, false),
            bookPath(std::move(bookPath)),
      bookTitle(std::move(bookTitle)),
      bookAuthor(std::move(bookAuthor)),
      isCompleted(isCompleted),
      seriesName(std::move(seriesName)),
      seriesPart(seriesPart),
      ao3WorkId(std::move(ao3WorkId)),
      ao3UpdateDate(std::move(ao3UpdateDate)),
      spineCountBeforeDownload(spineCountBeforeDownload),
      hadAfterword(hadAfterword),
      ao3LibraryReturnIndex(ao3LibraryReturnIndex),
      dashboardReturnTab(dashboardReturnTab),
      dashboardReturnIndex(dashboardReturnIndex) {
          
  // Slots: TITLE = 12pt, BODY = 10pt, SMALL = 8pt. Weight is a TextStyle flag.
  uiTarget.setFont(fui::GfxRendererTarget::FONT_TITLE, UI_12_FONT_ID);
  uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, UI_10_FONT_ID);
  uiTarget.setFont(fui::GfxRendererTarget::FONT_SMALL, SMALL_FONT_ID);
  
  buildActiveRows();
}

void Ao3EndOfBookActivity::buildActiveRows() {
  activeRows.clear();
  isBookmarked = Ao3Paths::isInBookmarks(bookPath);
  if (!isBookmarked) {
    const uint32_t pathHash = static_cast<uint32_t>(std::hash<std::string>{}(bookPath));
    isBookmarked = Ao3Librarian::hasLiveHash(Ao3Paths::BOOKMARKS_INDEX, pathHash);
  }
  {
    const uint32_t pathHash = static_cast<uint32_t>(std::hash<std::string>{}(bookPath));
    inReadIndex = Ao3Librarian::hasLiveHash(Ao3Paths::READ_INDEX, pathHash);
  }
  const int flags = Ao3Librarian::getRecordFlags(bookPath);
  statusFinished = flags >= 0 && statusFromIndexFlags(static_cast<uint8_t>(flags)) ==
                                      static_cast<uint8_t>(BookStatus::FINISHED);
  inReadFolder = Ao3ArchiveHelper::isInAo3ReadFolder(bookPath) ||
                 (Ao3ArchiveHelper::isInReadFolder(bookPath) && !isBookmarked);
  libraryMode = isBookmarked ? Ao3LibraryMode::BOOKMARKS : Ao3LibraryMode::REGULAR;
  activeRows.push_back(ROW_GO_HOME);
  activeRows.push_back(ROW_AO3_PAGE);
  if (!seriesName.empty()) {
    activeRows.push_back(ROW_SERIES);
  }
  if (!isCompleted) {
    activeRows.push_back(ROW_UPDATE);
  }
  if (!statusFinished) activeRows.push_back(ROW_MARK_FINISHED);
  if (inReadFolder) {
    activeRows.push_back(ROW_ARCHIVE);
  } else {
    activeRows.push_back(ROW_BOOKMARK);
    activeRows.push_back(ROW_READ_INDEX);
    activeRows.push_back(ROW_ARCHIVE);
  }
  if (!activeRows.empty() && nav.selected >= static_cast<int>(activeRows.size())) {
    nav.selected = static_cast<int>(activeRows.size()) - 1;
  }
}

bool Ao3EndOfBookActivity::isRowEnabled(int index) const {
  (void)index;
  return true;
}

void Ao3EndOfBookActivity::loadBookInfo() {
  // The reader normally passes these in; only open the epub if it didn't.
  if (!bookTitle.empty()) return;
  auto epub = std::make_unique<Epub>(bookPath, "/.crosspoint");
  if (epub->load(false, true)) {
    bookTitle = epub->getTitle();
    bookAuthor = epub->getAuthor();
  }
}

void Ao3EndOfBookActivity::onEnter() {
  enterMs = millis();
  loadBookInfo();
  UiListActivity::onEnter();
  requestUpdate(true);
}

int Ao3EndOfBookActivity::listCount() const {
  return activeRows.size();
}

void Ao3EndOfBookActivity::drawFooter() {
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_CONFIRM), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

// ---------------------------------------------------------------------------
//  UI Layout & Rendering
// ---------------------------------------------------------------------------

void Ao3EndOfBookActivity::buildScreen(UiScreen& uiScreen) {
  const auto& metrics = UITheme::getInstance().getMetrics();

  fui::DrawTarget& target = uiScreen.target();
  const fui::ThemeTokens& theme = uiScreen.theme();

  // Title sits TITLE_TOP_REF px from the top on the reference screen height.
  const int16_t titleTop =
      static_cast<int16_t>(TITLE_TOP_REF * uiScreen.device().height / REF_SCREEN_HEIGHT);
  uiScreen.setContentMarginFromScreen(fui::Insets{
      titleTop,
      0,
      static_cast<int16_t>(metrics.buttonHintsHeight + theme.spaceMd),
      0});

  // --- Text roles (size comes from the font slot, weight from the flag) ---
  fui::TextStyle titleStyle = theme.titleText;  // 12pt bold
  titleStyle.align = fui::TextAlign::Center;
  titleStyle.bold = true;
  titleStyle.maxLines = 2;

  fui::TextStyle authorStyle = theme.bodyText;  // 10pt regular
  authorStyle.align = fui::TextAlign::Center;

  fui::TextStyle statusStyle = theme.bodyText;  // 10pt bold
  statusStyle.align = fui::TextAlign::Center;
  statusStyle.bold = true;

  fui::TextStyle hintStyle = theme.smallText;  // 8pt regular
  hintStyle.align = fui::TextAlign::Center;
  hintStyle.maxLines = 1;

  // Larger than the old 8pt banner and centered in the reading flow.
  fui::TextStyle kudosStyle = theme.bodyText;
  kudosStyle.align = fui::TextAlign::Center;
  kudosStyle.maxLines = 3;

  auto iconFor = [this](int i) -> fui::BitmapRef {
    switch (activeRows[i]) {
      case ROW_GO_HOME:  return fui::bitmapFromIcon(icon_go_home_32);
      case ROW_AO3_PAGE: return fui::bitmapFromIcon(icon_ao3_page_32);
      case ROW_SERIES:   return fui::bitmapFromIcon(icon_series_fic_32);
      case ROW_UPDATE:   return fui::bitmapFromIcon(icon_update_fic_32);
      case ROW_MARK_FINISHED: return fui::bitmapFromIcon(icon_mark_finished_32);
      case ROW_BOOKMARK: return fui::bitmapFromIcon(isBookmarked ? icon_bookmarkremove_fic_32 : icon_bookmark_fic_32);
      case ROW_READ_INDEX: return fui::bitmapFromIcon(icon_archive_fic_32);
      case ROW_ARCHIVE:  return fui::bitmapFromIcon(icon_archive_fic_32);
    }
    return {};
  };

  fui::TextStyle buttonText = theme.bodyText;  // 10pt regular, left aligned
  buttonText.align = fui::TextAlign::Left;

  // --- Kudos reminder: drawn between the status and the first action ---
  static const char* const kKudosText = "Remember to leave kudos and a comment on the AO3 story page. :)";
  // --- Measure every block first so the free space can be split evenly ---
  const fui::Rect topArea =
      uiScreen.body().inset(fui::makeInsets(0, TEXT_SIDE_MARGIN, 0, TEXT_SIDE_MARGIN));
  const fui::Rect body = uiScreen.body();

  static const char* const kHintLine1 = "Scan AO3 Page QR or select Update";
  static const char* const kHintLine2 = "to check for new chapters.";
  const char* statusText = isCompleted ? "End of Book" : "Current End Reached.";

  // Title, series and author: max two lines each, truncated with "..".
  const std::string titleText = fitTwoLines(target, bookTitle, titleStyle, topArea.width);
  std::string seriesText;
  if (!seriesName.empty()) {
    seriesText = fitTwoLines(target, "Book " + std::to_string(seriesPart) + " of " + seriesName, authorStyle,
                             topArea.width);
  }
  std::string authorText;
  if (!bookAuthor.empty()) {
    authorText = fitTwoLines(target, "by " + bookAuthor, authorStyle, topArea.width);
  }

  auto heightOf = [&](const char* text, const fui::TextStyle& style) {
    return fui::measureWrappedText(target, text, style, topArea.width).height;
  };
  const int16_t titleH = heightOf(titleText.c_str(), titleStyle);
  const int16_t seriesH = seriesText.empty() ? 0 : heightOf(seriesText.c_str(), authorStyle);
  const int16_t authorH = authorText.empty() ? 0 : heightOf(authorText.c_str(), authorStyle);
  const int16_t statusH = heightOf(statusText, statusStyle);
  const int16_t hintLineH = heightOf(kHintLine1, hintStyle);
  const int16_t hintH = isCompleted ? 0 : static_cast<int16_t>(2 * hintLineH);
  const int16_t statusBlockH = static_cast<int16_t>(statusH + (isCompleted ? 0 : theme.spaceSm + hintH));
  const int16_t kudosH = heightOf(kKudosText, kudosStyle);

  auto labelFor = [this](int i) -> const char* {
    switch (activeRows[i]) {
      case ROW_AO3_PAGE: return "AO3 Page";
      case ROW_SERIES:   return "Series";
      case ROW_UPDATE:   return "Update";
      case ROW_MARK_FINISHED: return "Mark as Finished";
      case ROW_BOOKMARK: return isBookmarked ? "Remove B." : "Bookmark";
      case ROW_READ_INDEX: return inReadIndex ? "Undo repo" : "Repository";
      case ROW_ARCHIVE:  return inReadFolder ? "Restore" : "Read folder";
      case ROW_GO_HOME:  return "Go Home";
    }
    return "";
  };
  const int count = listCount();
  int16_t widest = 0;
  for (int i = 0; i < count; i++) {
    const int16_t w = target.measureText(buttonText.font, labelFor(i), buttonText).width;
    if (w > widest) widest = w;
  }
  const int16_t textOffset = BUTTON_ICON_PAD + BUTTON_ICON_SIZE + BUTTON_TEXT_GAP;
  int16_t btnWidth = static_cast<int16_t>(textOffset + widest + BUTTON_RIGHT_PAD);
  if (btnWidth > body.width) btnWidth = body.width;
  const int16_t buttonsH =
      static_cast<int16_t>(count * BUTTON_HEIGHT + (count > 0 ? (count - 1) * BUTTON_GAP : 0));

  // --- Top block: title, optional series, author ---
  int16_t y = topArea.y;
  auto drawLine = [&](const char* text, const fui::TextStyle& style, int16_t h, int16_t gapAfter) {
    target.text(fui::Rect{topArea.x, y, topArea.width, h}, text, style);
    y = static_cast<int16_t>(y + h + gapAfter);
  };
  drawLine(titleText.c_str(), titleStyle, titleH, 0);
  if (!seriesText.empty()) {
    y = static_cast<int16_t>(y + theme.spaceSm);  // title -> series
    drawLine(seriesText.c_str(), authorStyle, seriesH, 0);
  }
  if (!authorText.empty()) {
    y = static_cast<int16_t>(y + AUTHOR_GAP);  // series (or title) -> author
    drawLine(authorText.c_str(), authorStyle, authorH, 0);
  }
  const int16_t topBlockBottom = y;

  // Status, reminder and buttons share the remaining space. Go Home is the
  // first button, so the reminder is exactly between the status and Go Home.
  int16_t freeSpace = static_cast<int16_t>(body.y + body.height - topBlockBottom - statusBlockH - kudosH - buttonsH);
  if (freeSpace < 0) freeSpace = 0;
  const int16_t gap = static_cast<int16_t>(freeSpace / 4);

  // --- Status block ---
  y = static_cast<int16_t>(topBlockBottom + gap);
  if (isCompleted) {
    drawLine(statusText, statusStyle, statusH, 0);
  } else {
    drawLine(statusText, statusStyle, statusH, theme.spaceSm);
    drawLine(kHintLine1, hintStyle, hintLineH, 0);
    drawLine(kHintLine2, hintStyle, hintLineH, 0);
  }

  // --- Centered kudos reminder ---
  y = static_cast<int16_t>(topBlockBottom + gap + statusBlockH + gap);
  target.text(fui::Rect{topArea.x, y, topArea.width, kudosH}, kKudosText, kudosStyle);

  // --- Buttons ---
  int16_t btnY = static_cast<int16_t>(y + kudosH + gap);
  const int16_t startX = static_cast<int16_t>(body.x + (body.width - btnWidth) / 2);

  fui::StyleSet buttonStyles = fui::outlinedButtonStyles(BUTTON_RADIUS);
  buttonStyles.selected.background = fui::Paint::dither(fui::Color::LightGray);

  for (int i = 0; i < count; i++) {
    const fui::Rect btnRect{startX, btnY, btnWidth, BUTTON_HEIGHT};
    const bool enabled = isRowEnabled(i);
    // Touch: register the button's hit area; a tap arrives as ACTION_ROW with
    // value = i and the base class selects the row and calls activateIndex().
    // Disabled rows get no hit area.
    if (enabled) uiScreen.frame().hit(btnRect, ACTION_ROW, static_cast<int16_t>(i), fui::InputTouch);

    const fui::BoxStyle& box = (i == nav.selected) ? buttonStyles.selected : buttonStyles.normal;
    target.fill(btnRect, box.background, box.radius);
    target.stroke(btnRect, box.border, box.borderWidth, box.radius);

    const fui::Rect iconRect{static_cast<int16_t>(btnRect.x + BUTTON_ICON_PAD),
                             static_cast<int16_t>(btnRect.y + (BUTTON_HEIGHT - BUTTON_ICON_SIZE) / 2),
                             BUTTON_ICON_SIZE, BUTTON_ICON_SIZE};
    target.bitmap(iconRect, iconFor(i), fui::BitmapMode::Center);

    const fui::Rect textRect{static_cast<int16_t>(btnRect.x + textOffset), btnRect.y,
                             static_cast<int16_t>(btnRect.width - textOffset - 4), btnRect.height};
    target.text(textRect, labelFor(i), buttonText);

    if (!enabled) {
      for (int py = btnRect.y; py < btnRect.y + btnRect.height; py++)
        for (int px = btnRect.x; px < btnRect.x + btnRect.width; px++)
          if ((px + py) % 2 == 0) renderer.drawPixel(px, py, false);
    }

    btnY = static_cast<int16_t>(btnY + BUTTON_HEIGHT + BUTTON_GAP);
  }
}

// ---------------------------------------------------------------------------
//  Input Handlers
// ---------------------------------------------------------------------------

void Ao3EndOfBookActivity::stepSelection(int delta) {
  const int count = listCount();
  if (count <= 0) return;
  {
    RenderLock lock(*this);  // the render task reads nav while building the screen
    int next = nav.selected;
    for (int n = 0; n < count; n++) {
      next = (next + delta % count + count) % count;
      if (isRowEnabled(next)) break;
    }
    nav.selected = next;
  }
  requestUpdate(true);
}

void Ao3EndOfBookActivity::navigateButtons() {
  buttonNavigator.onNext([this] { if (millis() - enterMs > 300) stepSelection(1); });
  buttonNavigator.onPrevious([this] { if (millis() - enterMs > 300) stepSelection(-1); });
}

bool Ao3EndOfBookActivity::handleButtons() {
  if (millis() - enterMs < 300) return true;
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }

  // Back: holding it fires the AO3 library / file browser jump as soon as the
  // hold time is reached...
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Back, BACK_LONG_PRESS_MS)) {
    backHoldHandled = true;
    returnToLibraryOrBrowser();
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (backHoldHandled) {  // the hold already acted; swallow the release
      backHoldHandled = false;
    } else if (fileMoved) {
      returnToLibraryOrBrowser();  // a reader below would still point at the old path
    } else {
      finish();
    }
    return true;
  }

  // REMOVED: The redundant ReaderUtils::detectPageTurn check here, 
  // as buttonNavigator / UiListActivity already handles list movement.

  // Touch is not handled here: the base loop routes taps to the hit areas...
  return false;
}

void Ao3EndOfBookActivity::activateIndex(int index) {
  if (index < 0 || index >= static_cast<int>(activeRows.size())) return;
  app.clearTapFlash();

  switch (activeRows[index]) {
    case ROW_AO3_PAGE:
      // Stacked on top of this screen (not replacing it), so Back returns here.
      startActivityForResult(std::make_unique<Ao3PageQrActivity>(renderer, mappedInput, bookPath),
                             [this](const ActivityResult&) { requestUpdate(true); });
      break;

    case ROW_SERIES:
      launchSeriesActivity();
      break;

    case ROW_UPDATE: {
      const auto path = bookPath;
      const auto spineCount = spineCountBeforeDownload;
      const auto afterword = hadAfterword;
      
      startActivityForResult(std::make_unique<AO3SyncActivity>(renderer, mappedInput, ao3WorkId, ao3UpdateDate, path),
        [this, path, spineCount, afterword](const ActivityResult& res) {
          auto epub = std::make_unique<Epub>(path, "/.crosspoint");

          if (!res.isCancelled && std::holds_alternative<AO3Result>(res.data)) {
            const auto& ao3Res = std::get<AO3Result>(res.data);
            if (ao3Res.downloaded) {
              isCompleted = ao3Res.isCompleted;
              epub->saveAo3Info(epub->getAo3WorkId(), ao3Res.scrapedDate, ao3Res.isCompleted);
              Ao3Librarian::setRecordFlag(path, kIndexMetaCompleted, ao3Res.isCompleted);
              std::string cachePath = epub->getCachePath();
              Storage.remove((cachePath + "/book.bin").c_str());
              Storage.removeDir((cachePath + "/sections").c_str());
              Storage.removeDir((cachePath + "/html").c_str());

              int firstNewChapter = spineCount;
              if (afterword && spineCount > 0) {
                firstNewChapter -= 1;
              }
              EpubReaderUtils::saveProgress(*epub, firstNewChapter, 0, spineCount, std::nullopt, BookStatus::NEW_CHAPTER_AVAILABLE);
              Ao3Librarian::setRecordStatus(path, static_cast<uint8_t>(BookStatus::NEW_CHAPTER_AVAILABLE));
            } else {
              if (ao3Res.updateFound) {
                EpubReaderUtils::saveProgress(*epub, spineCount, 0, spineCount, std::nullopt, BookStatus::NEW_CHAPTER_AVAILABLE);
                Ao3Librarian::setRecordStatus(path, static_cast<uint8_t>(BookStatus::NEW_CHAPTER_AVAILABLE));
              } else {
                EpubReaderUtils::saveProgress(*epub, spineCount, 0, spineCount, std::nullopt, BookStatus::WAITING_FOR_CHAPTER);
                Ao3Librarian::setRecordStatus(path, static_cast<uint8_t>(BookStatus::WAITING_FOR_CHAPTER));
              }
            }
          } else {
            EpubReaderUtils::saveProgress(*epub, spineCount, 0, spineCount, std::nullopt, BookStatus::WAITING_FOR_CHAPTER);
            Ao3Librarian::setRecordStatus(path, static_cast<uint8_t>(BookStatus::WAITING_FOR_CHAPTER));
          }
          buildActiveRows();
          requestUpdate(true);
        });
      break;
    }

    case ROW_MARK_FINISHED: {
      // Status only: deliberately no bookmark/repository/archive helper and no
      // path mutation. Repository and Read folder remain separate actions.
      auto epub = std::make_unique<Epub>(bookPath, "/.crosspoint");
      if (epub->load(false, true)) {
        const int end = epub->getSpineItemsCount();
        EpubReaderUtils::saveProgress(*epub, end, 0, end, std::nullopt, BookStatus::FINISHED);
      }
      Ao3Librarian::setRecordFinished(bookPath, true);
      Ao3Librarian::setRecordStatus(bookPath, static_cast<uint8_t>(BookStatus::FINISHED));
      NEW_CHAPTERS_STORE.loadFromFile();
      NEW_CHAPTERS_STORE.removeByPath(bookPath);
      NEW_CHAPTERS_STORE.clearEntries();
      AO3_WIPS_STORE.loadFromFile();
      AO3_WIPS_STORE.removeBook(bookPath);
      AO3_WIPS_STORE.clearEntries();
      {
        RenderLock lock(*this);
        GUI.drawPopup(renderer, "Marked as Finished");
        delay(800);
      }
      buildActiveRows();
      requestUpdate(true);
      break;
    }

    case ROW_BOOKMARK: {
      const bool wasBookmarked = isBookmarked;
      std::string newPath;
      {
        RenderLock lock(*this);
        GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
        newPath = wasBookmarked ? Ao3ArchiveHelper::restoreBookmark(bookPath)
                                : Ao3ArchiveHelper::bookmarkFic(bookPath);
        if (!newPath.empty()) {
          GUI.drawPopup(renderer, wasBookmarked ? "Bookmark Removed" : "Fic Bookmarked");
          delay(800);
          if (newPath != bookPath) {
            bookPath = newPath;
            fileMoved = true;
          }
          buildActiveRows();
        }
      }
      if (newPath.empty()) {
        startActivityForResult(
            std::make_unique<ConfirmationActivity>(
                renderer, mappedInput,
                wasBookmarked ? "Cannot Remove Bookmark" : "Cannot Bookmark",
                wasBookmarked ? "Check your AO3 folder setting and library space."
                              : "The fic must be indexed and the bookmark list not full."),
            [this](const ActivityResult&) { requestUpdate(true); });
        break;
      }
      requestUpdate(true);
      break;
    }

    case ROW_READ_INDEX: {
      const bool was = inReadIndex;
      std::string newPath;
      {
        RenderLock lock(*this);
        GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
        newPath = was ? Ao3ArchiveHelper::removeFromReadIndex(bookPath)
                      : Ao3ArchiveHelper::moveToReadIndex(bookPath);
        if (!newPath.empty()) {
          GUI.drawPopup(renderer, was ? "Returned to Library" : "Moved to AO3 Repository");
          delay(800);
          buildActiveRows();
        }
      }
      if (newPath.empty()) requestUpdate(true);
      else requestUpdate(true);
      break;
    }

    case ROW_ARCHIVE: {
      if (inReadFolder) {
        const std::string restored = Ao3ArchiveHelper::restoreFic(bookPath);
        if (restored.empty()) { requestUpdate(true); break; }
        bookPath = restored;
        fileMoved = true;
        buildActiveRows();
        requestUpdate(true);
        break;
      }
      auto handler = [this](const ActivityResult& res) {
        if (res.isCancelled) { requestUpdate(true); return; }
        const std::string moved = Ao3ArchiveHelper::archiveFic(bookPath);
        if (moved.empty()) { requestUpdate(true); return; }
        bookPath = moved;
        fileMoved = true;
        buildActiveRows();
        requestUpdate(true);
      };
      startActivityForResult(std::make_unique<ConfirmationActivity>(
          renderer, mappedInput, "Move to Read Folder?",
          "The fic moves into the Read folder inside your AO3 library."),
          handler);
      break;
    }

    case ROW_GO_HOME:
      onGoHome();
      break;
  }
}

// ---------------------------------------------------------------------------
//  Helpers
// ---------------------------------------------------------------------------

void Ao3EndOfBookActivity::launchSeriesActivity() {
  const uint32_t originHash = static_cast<uint32_t>(std::hash<std::string>{}(bookPath));
  char truncatedName[32];
  strncpy(truncatedName, seriesName.c_str(), 31);
  truncatedName[31] = '\0';
  const uint32_t seriesHash = fnv1a_local(truncatedName);

  activityManager.replaceActivity(std::make_unique<Ao3EndOfBookSeriesActivity>(
      renderer, mappedInput,
      seriesName,
      seriesHash,
      originHash,
      bookPath));
}

void Ao3EndOfBookActivity::returnToLibraryOrBrowser() {
  if (dashboardReturnTab >= 0) {
    activityManager.goToRecentBooks(dashboardReturnTab, dashboardReturnIndex, bookPath);
  } else if (ao3LibraryReturnIndex >= 0) {
    activityManager.goToAo3Library(static_cast<size_t>(ao3LibraryReturnIndex), libraryMode);
  } else {
    activityManager.goToFileBrowser(bookPath);
  }
}
