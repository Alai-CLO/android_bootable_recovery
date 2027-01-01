/*
 * Copyright (C) 2011 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "recovery_ui/screen_ui.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <android-base/chrono_utils.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>

#include "minui/minui.h"
#include "otautil/paths.h"
#include "recovery_ui/alai_fonts.h"
#include "recovery_ui/device.h"
#include "recovery_ui/ui.h"

namespace {

static const AlaiGlyph* FindAlaiGlyph(const AlaiFontMetrics& fm, const GRSurface* tex, char ch,
                                      bool is_pct_font) {
  if (!tex) return nullptr;
  int idx = -1;
  if (is_pct_font) {
    if (ch >= '0' && ch <= '9') {
      idx = ch - '0';
    } else if (ch == '%') {
      idx = 10;
    }
  } else {
    unsigned char uc = static_cast<unsigned char>(ch);
    if (uc < fm.first_char || uc >= fm.first_char + fm.char_count) {
      uc = '?';
    }
    idx = static_cast<int>(uc - fm.first_char);
  }
  if (idx < 0 || idx >= fm.char_count) return nullptr;
  return &fm.glyphs[idx];
}

static int MeasureAlaiText(const AlaiFontMetrics& fm, const GRSurface* tex, const std::string& text,
                           float scale, float tracking = 0.0f, bool is_pct_font = false) {
  if (!tex || text.empty()) return 0;
  float w = 0.0f;
  for (size_t i = 0; i < text.size(); ++i) {
    const AlaiGlyph* g = FindAlaiGlyph(fm, tex, text[i], is_pct_font);
    if (!g) continue;
    w += static_cast<float>(g->adv) * scale;
    if (i + 1 < text.size()) w += tracking;
  }
  return static_cast<int>(std::lround(w));
}

static std::string FitAlaiText(const AlaiFontMetrics& fm, const GRSurface* tex,
                               const std::string& text, float scale, int max_w,
                               float tracking = 0.0f, bool is_pct_font = false) {
  if (max_w <= 0 || MeasureAlaiText(fm, tex, text, scale, tracking, is_pct_font) <= max_w) {
    return text;
  }
  const std::string ell = "...";
  std::string out = text;
  while (out.size() > 1) {
    out.pop_back();
    if (MeasureAlaiText(fm, tex, out + ell, scale, tracking, is_pct_font) <= max_w) {
      return out + ell;
    }
  }
  return out;
}

static int DrawAlaiText(const AlaiFontMetrics& fm, const GRSurface* tex, int x, int y,
                        const std::string& text, float scale, float tracking = 0.0f,
                        bool is_pct_font = false) {
  if (!tex || text.empty()) return 0;
  float pen_x = static_cast<float>(x);
  for (size_t i = 0; i < text.size(); ++i) {
    const AlaiGlyph* g = FindAlaiGlyph(fm, tex, text[i], is_pct_font);
    if (!g) continue;
    if (g->w > 0 && g->h > 0) {
      int dx = static_cast<int>(std::lround(pen_x + static_cast<float>(g->xoff) * scale));
      int dy = static_cast<int>(std::lround(static_cast<float>(y) + static_cast<float>(g->yoff) * scale));
      int dw = std::max(1, static_cast<int>(std::lround(static_cast<float>(g->w) * scale)));
      int dh = std::max(1, static_cast<int>(std::lround(static_cast<float>(g->h) * scale)));
      gr_blit_alpha_scaled(tex, g->x, g->y, g->w, g->h, dx, dy, dw, dh);
    }
    pen_x += static_cast<float>(g->adv) * scale;
    if (i + 1 < text.size()) pen_x += tracking;
  }
  return static_cast<int>(std::lround(pen_x)) - x;
}

static std::string ReadBatteryText(bool& charging, int& pct_out) {
  charging = false;
  pct_out = -1;
  std::string cap_raw;
  if (!android::base::ReadFileToString("/sys/class/power_supply/battery/capacity", &cap_raw)) {
    return "";
  }
  int cap = -1;
  if (!android::base::ParseInt(android::base::Trim(cap_raw), &cap, 0, 100)) {
    return "";
  }
  pct_out = cap;
  std::string status_raw;
  if (android::base::ReadFileToString("/sys/class/power_supply/battery/status", &status_raw)) {
    std::string st = android::base::Trim(status_raw);
    charging = (st == "Charging" || st == "Full");
  }
  return std::to_string(cap) + "%";
}

static std::string ReadClockText() {
  time_t now_t = time(nullptr);
  struct tm tm_buf;
  if (now_t <= 0 || localtime_r(&now_t, &tm_buf) == nullptr || tm_buf.tm_year < 100) {
    return "--:--";
  }
  return android::base::StringPrintf("%02d:%02d", tm_buf.tm_hour, tm_buf.tm_min);
}

static std::string ToUpperAscii(std::string s) {
  for (char& c : s) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return s;
}

}  // namespace

enum DirectRenderManager {
    DRM_INNER,
    DRM_OUTER,
};

// Return the current time as a double (including fractions of a second).
static double now() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return tv.tv_sec + tv.tv_usec / 1000000.0;
}

Menu::Menu(size_t initial_selection, const DrawInterface& draw_func)
    : selection_(initial_selection), draw_funcs_(draw_func) {}

size_t Menu::selection() const {
  return selection_;
}

TextMenu::TextMenu(bool scrollable, size_t max_items, size_t max_length,
                   const std::vector<std::string>& headers, const std::vector<std::string>& items,
                   size_t initial_selection, int char_height, const DrawInterface& draw_funcs)
    : Menu(initial_selection, draw_funcs),
      scrollable_(scrollable),
      max_display_items_(max_items),
      max_item_length_(max_length),
      text_headers_(headers),
      menu_start_(0),
      char_height_(char_height) {
  CHECK_LE(max_items, static_cast<size_t>(std::numeric_limits<int>::max()));

  // It's fine to have more entries than text_rows_ if scrollable menu is supported.
  size_t items_count = scrollable_ ? items.size() : std::min(items.size(), max_display_items_);
  for (size_t i = 0; i < items_count; ++i) {
    text_items_.emplace_back(items[i].substr(0, max_item_length_));
  }

  CHECK(!text_items_.empty());
}

const std::vector<std::string>& TextMenu::text_headers() const {
  return text_headers_;
}

std::string TextMenu::TextItem(size_t index) const {
  CHECK_LT(index, text_items_.size());

  return text_items_[index];
}

size_t TextMenu::MenuStart() const {
  return menu_start_;
}

size_t TextMenu::MenuEnd() const {
  return std::min(ItemsCount(), menu_start_ + max_display_items_);
}

size_t TextMenu::ItemsCount() const {
  return text_items_.size();
}

bool TextMenu::ItemsOverflow(std::string* cur_selection_str) const {
  if (!scrollable_ || ItemsCount() <= max_display_items_) {
    return false;
  }

  *cur_selection_str =
      android::base::StringPrintf("Current item: %zu/%zu", selection_ + 1, ItemsCount());
  return true;
}

// TODO(xunchang) modify the function parameters to button up & down.
int TextMenu::Select(int sel) {
  CHECK_LE(ItemsCount(), static_cast<size_t>(std::numeric_limits<int>::max()));
  int count = ItemsCount();

  // Wraps the selection at boundary if the menu is not scrollable.
  if (!scrollable_) {
    if (sel < 0) {
      selection_ = count - 1;
    } else if (sel >= count) {
      selection_ = 0;
    } else {
      selection_ = sel;
    }

    return selection_;
  }

  if (sel < 0) {
    selection_ = 0;
  } else if (sel >= count) {
    selection_ = count - 1;
  } else {
    if (static_cast<size_t>(sel) < menu_start_) {
      menu_start_--;
    } else if (static_cast<size_t>(sel) >= MenuEnd()) {
      menu_start_++;
    }
    selection_ = sel;
  }

  return selection_;
}

int TextMenu::Scroll(int updown) {
  return Scroll(updown, max_display_items_);
}

int TextMenu::Scroll(int updown, size_t max_visible) {
  const size_t count = ItemsCount();
  const size_t vis = std::max<size_t>(1, std::min(max_visible, count));
  if (count <= vis) {
    return selection_;
  }
  if (updown > 0 && menu_start_ + vis < count) {
    ++menu_start_;
  } else if (updown < 0 && menu_start_ > 0) {
    --menu_start_;
  }
  // Keep selection visible so Power confirms an on-screen row and redraw does not snap back.
  if (selection_ < menu_start_) {
    selection_ = menu_start_;
  } else if (selection_ >= menu_start_ + vis) {
    selection_ = menu_start_ + vis - 1;
  }
  return selection_;
}

void TextMenu::SetMenuStart(size_t start) {
  if (ItemsCount() == 0) {
    menu_start_ = 0;
    return;
  }
  menu_start_ = std::min(start, ItemsCount() - 1);
}

int TextMenu::DrawHeader(int x, int y) const {
  int offset = 0;

  draw_funcs_.SetColor(UIElement::HEADER);
  if (!scrollable()) {
    offset += draw_funcs_.DrawWrappedTextLines(x, y + offset, text_headers());
  } else {
    offset += draw_funcs_.DrawTextLines(x, y + offset, text_headers());
    // Show the current menu item number in relation to total number if items don't fit on the
    // screen.
    std::string cur_selection_str;
    if (ItemsOverflow(&cur_selection_str)) {
      offset += draw_funcs_.DrawTextLine(x, y + offset, cur_selection_str, true);
    }
  }

  return offset;
}

int TextMenu::DrawItems(int x, int y, int screen_width, bool long_press) const {
  int offset = 0;

  // Do not draw the horizontal rule for wear devices.
  if (!scrollable()) {
    offset += draw_funcs_.DrawHorizontalRule(y + offset) + 4;
    draw_funcs_.SetColor(UIElement::MENU);
    for (size_t i = MenuStart(); i < MenuEnd(); ++i) {
      bool bold = false;
      if (i == selection()) {
        draw_funcs_.SetColor(long_press ? UIElement::MENU_SEL_BG_ACTIVE : UIElement::MENU_SEL_BG);
        int bar_height = char_height_ + 4;
        draw_funcs_.DrawHighlightBar(0, y + offset - 2, screen_width, bar_height);
        draw_funcs_.SetColor(UIElement::MENU_SEL_FG);
        bold = true;
      }
      offset += draw_funcs_.DrawTextLine(x, y + offset, TextItem(i), bold);
      draw_funcs_.SetColor(UIElement::MENU);
    }
    offset += draw_funcs_.DrawHorizontalRule(y + offset);
    return offset;
  }

  const int char_w = gr_sys_font() ? gr_sys_font()->char_width : std::max(8, char_height_ / 2);
  const int row_pad_y = std::max(8, char_height_ / 2);
  const int row_height = char_height_ + row_pad_y * 2;
  const int row_gap = std::max(4, char_height_ / 6);
  const int bar_x = std::max(16, x - std::max(16, char_w * 2));
  const int bar_width = std::max(char_w, screen_width - bar_x * 2);

  offset += row_gap * 2;
  for (size_t i = MenuStart(); i < MenuEnd(); ++i) {
    bool bold = false;
    if (i == selection()) {
      // Elevated pill highlight bar with left accent stripe.
      draw_funcs_.SetColor(long_press ? UIElement::MENU_SEL_BG_ACTIVE : UIElement::MENU_SEL_BG);
      draw_funcs_.DrawHighlightBar(bar_x, y + offset, bar_width, row_height);

      draw_funcs_.SetColor(UIElement::INFO);
      draw_funcs_.DrawHighlightBar(bar_x, y + offset, std::max(4, char_w / 2), row_height);

      draw_funcs_.SetColor(UIElement::MENU_SEL_FG);
      bold = true;
    } else {
      // Keep unselected card subtle in fallback renderer.
      draw_funcs_.SetColor(UIElement::TEXT_FILL);
      draw_funcs_.DrawHighlightBar(bar_x, y + offset, bar_width, row_height);
      draw_funcs_.SetColor(UIElement::MENU);
    }
    draw_funcs_.DrawTextLine(x, y + offset + row_pad_y, TextItem(i), bold);
    offset += row_height + row_gap;
  }

  offset += row_gap * 2;
  return offset;
}

GraphicMenu::GraphicMenu(const GRSurface* graphic_headers,
                         const std::vector<const GRSurface*>& graphic_items,
                         size_t initial_selection, const DrawInterface& draw_funcs)
    : Menu(initial_selection, draw_funcs) {
  graphic_headers_ = graphic_headers->Clone();
  graphic_items_.reserve(graphic_items.size());
  for (const auto& item : graphic_items) {
    graphic_items_.emplace_back(item->Clone());
  }
}

// Define destructor out-of-line so that GRSurface is defined for unique_ptr.
GraphicMenu::~GraphicMenu() = default;

int GraphicMenu::Select(int sel) {
  CHECK_LE(graphic_items_.size(), static_cast<size_t>(std::numeric_limits<int>::max()));
  int count = graphic_items_.size();

  // Wraps the selection at boundary if the menu is not scrollable.
  if (sel < 0) {
    selection_ = count - 1;
  } else if (sel >= count) {
    selection_ = 0;
  } else {
    selection_ = sel;
  }

  return selection_;
}

int GraphicMenu::DrawHeader(int x, int y) const {
  draw_funcs_.SetColor(UIElement::HEADER);
  draw_funcs_.DrawTextIcon(x, y, graphic_headers_.get());
  return graphic_headers_->height;
}

int GraphicMenu::DrawItems(int x, int y, int screen_width, bool long_press) const {
  int offset = 0;

  draw_funcs_.SetColor(UIElement::MENU);
  offset += draw_funcs_.DrawHorizontalRule(y + offset) + 4;

  for (size_t i = 0; i < graphic_items_.size(); i++) {
    auto& item = graphic_items_[i];
    if (i == selection_) {
      draw_funcs_.SetColor(long_press ? UIElement::MENU_SEL_BG_ACTIVE : UIElement::MENU_SEL_BG);

      int bar_height = item->height + 4;
      draw_funcs_.DrawHighlightBar(0, y + offset - 2, screen_width, bar_height);

      // Bold white text for the selected item.
      draw_funcs_.SetColor(UIElement::MENU_SEL_FG);
    }
    draw_funcs_.DrawTextIcon(x, y + offset, item.get());
    offset += item->height;

    draw_funcs_.SetColor(UIElement::MENU);
  }
  offset += draw_funcs_.DrawHorizontalRule(y + offset);

  return offset;
}

bool GraphicMenu::Validate(size_t max_width, size_t max_height, const GRSurface* graphic_headers,
                           const std::vector<const GRSurface*>& graphic_items) {
  int offset = 0;
  if (!ValidateGraphicSurface(max_width, max_height, offset, graphic_headers)) {
    return false;
  }
  offset += graphic_headers->height;

  for (const auto& item : graphic_items) {
    if (!ValidateGraphicSurface(max_width, max_height, offset, item)) {
      return false;
    }
    offset += item->height;
  }

  return true;
}

bool GraphicMenu::ValidateGraphicSurface(size_t max_width, size_t max_height, int y,
                                         const GRSurface* surface) {
  if (!surface) {
    fprintf(stderr, "Graphic surface can not be null\n");
    return false;
  }

  if (surface->pixel_bytes != 1 || surface->width != surface->row_bytes) {
    fprintf(stderr, "Invalid graphic surface, pixel bytes: %zu, width: %zu row_bytes: %zu\n",
            surface->pixel_bytes, surface->width, surface->row_bytes);
    return false;
  }

  if (surface->width > max_width || surface->height > max_height - y) {
    fprintf(stderr,
            "Graphic surface doesn't fit into the screen. width: %zu, height: %zu, max_width: %zu,"
            " max_height: %zu, vertical offset: %d\n",
            surface->width, surface->height, max_width, max_height, y);
    return false;
  }

  return true;
}

ScreenRecoveryUI::ScreenRecoveryUI() : ScreenRecoveryUI(false) {}

constexpr int kDefaultMarginHeight = 0;
constexpr int kDefaultMarginWidth = 0;
constexpr int kDefaultAnimationFps = 30;

ScreenRecoveryUI::ScreenRecoveryUI(bool scrollable_menu)
    : margin_width_(
          android::base::GetIntProperty("ro.recovery.ui.margin_width", kDefaultMarginWidth)),
      margin_height_(
          android::base::GetIntProperty("ro.recovery.ui.margin_height", kDefaultMarginHeight)),
      animation_fps_(
          android::base::GetIntProperty("ro.recovery.ui.animation_fps", kDefaultAnimationFps)),
      density_(static_cast<float>(android::base::GetIntProperty("ro.sf.lcd_density", 160)) / 160.f),
      current_icon_(NONE),
      current_frame_(0),
      intro_done_(false),
      progressBarType(EMPTY),
      progressScopeStart(0),
      progressScopeSize(0),
      progress(0),
      pagesIdentical(false),
      text_cols_(0),
      text_rows_(0),
      text_(nullptr),
      text_col_(0),
      text_row_(0),
      show_text(false),
      show_text_ever(false),
      scrollable_menu_(scrollable_menu),
      file_viewer_text_(nullptr),
      stage(-1),
      max_stage(-1),
      locale_(""),
      rtl_locale_(false),
      is_graphics_available(false) {}

ScreenRecoveryUI::~ScreenRecoveryUI() {
  progress_thread_stopped_ = true;
  if (progress_thread_.joinable()) {
    progress_thread_.join();
  }
  // No-op if gr_init() (via Init()) was not called or had failed.
  gr_exit();
}

const GRSurface* ScreenRecoveryUI::GetCurrentFrame() const {
  if (current_icon_ == INSTALLING_UPDATE || current_icon_ == ERASING) {
    return intro_done_ ? loop_frames_[current_frame_].get() : intro_frames_[current_frame_].get();
  }
  return error_icon_.get();
}

const GRSurface* ScreenRecoveryUI::GetCurrentText() const {
  switch (current_icon_) {
    case ERASING:
      return erasing_text_.get();
    case ERROR:
      return error_text_.get();
    case INSTALLING_UPDATE:
      return installing_text_.get();
    case NO_COMMAND:
      return no_command_text_.get();
    case NONE:
      abort();
  }
}

int ScreenRecoveryUI::PixelsFromDp(int dp) const {
  return dp * density_;
}

// Here's the intended layout:

//          | portrait    large        landscape      large
// ---------+-------------------------------------------------
//      gap |
// icon     |                   (200dp)
//      gap |    68dp      68dp             56dp      112dp
// text     |                    (14sp)
//      gap |    32dp      32dp             26dp       52dp
// progress |                     (2dp)
//      gap |

// Note that "baseline" is actually the *top* of each icon (because that's how our drawing routines
// work), so that's the more useful measurement for calling code. We use even top and bottom gaps.

enum Layout { PORTRAIT = 0, PORTRAIT_LARGE = 1, LANDSCAPE = 2, LANDSCAPE_LARGE = 3, LAYOUT_MAX };
enum Dimension { TEXT = 0, ICON = 1, DIMENSION_MAX };
static constexpr int kLayouts[LAYOUT_MAX][DIMENSION_MAX] = {
  { 32, 68 },   // PORTRAIT
  { 32, 68 },   // PORTRAIT_LARGE
  { 26, 56 },   // LANDSCAPE
  { 52, 112 },  // LANDSCAPE_LARGE
};

int ScreenRecoveryUI::GetAnimationBaseline() const {
  return GetTextBaseline() - PixelsFromDp(kLayouts[layout_][ICON]) -
         gr_get_height(loop_frames_[0].get());
}

int ScreenRecoveryUI::GetTextBaseline() const {
  return GetProgressBaseline() - PixelsFromDp(kLayouts[layout_][TEXT]) -
         gr_get_height(installing_text_.get());
}

int ScreenRecoveryUI::GetProgressBaseline() const {
  int elements_sum = gr_get_height(loop_frames_[0].get()) + PixelsFromDp(kLayouts[layout_][ICON]) +
                     gr_get_height(installing_text_.get()) + PixelsFromDp(kLayouts[layout_][TEXT]) +
                     gr_get_height(progress_bar_fill_.get());
  int bottom_gap = (ScreenHeight() - elements_sum) / 2;
  return ScreenHeight() - bottom_gap - gr_get_height(progress_bar_fill_.get());
}

// Clear the screen and draw the currently selected background icon (if any).
// Should only be called with updateMutex locked.
void ScreenRecoveryUI::draw_background_locked() {
  pagesIdentical = false;
  gr_color(0, 0, 0, 255);
  gr_clear();
  if (current_icon_ != NONE) {
    if (max_stage != -1) {
      int stage_height = gr_get_height(stage_marker_empty_.get());
      int stage_width = gr_get_width(stage_marker_empty_.get());
      int x = (ScreenWidth() - max_stage * gr_get_width(stage_marker_empty_.get())) / 2;
      int y = ScreenHeight() - stage_height - margin_height_;
      for (int i = 0; i < max_stage; ++i) {
        const auto& stage_surface = (i < stage) ? stage_marker_fill_ : stage_marker_empty_;
        DrawSurface(stage_surface.get(), 0, 0, stage_width, stage_height, x, y);
        x += stage_width;
      }
    }

    const auto& text_surface = GetCurrentText();
    int text_x = (ScreenWidth() - gr_get_width(text_surface)) / 2;
    int text_y = GetTextBaseline();
    gr_color(255, 255, 255, 255);
    DrawTextIcon(text_x, text_y, text_surface);
  }
}

// Draws the animation and progress bar (if any) on the screen. Does not flip pages. Should only be
// called with updateMutex locked.
void ScreenRecoveryUI::draw_foreground_locked() {
  if (current_icon_ != NONE) {
    const auto& frame = GetCurrentFrame();
    int frame_width = gr_get_width(frame);
    int frame_height = gr_get_height(frame);
    int frame_x = (ScreenWidth() - frame_width) / 2;
    int frame_y = GetAnimationBaseline();
    if (frame_x >= 0 && frame_y >= 0 && (frame_x + frame_width) < ScreenWidth() &&
        (frame_y + frame_height) < ScreenHeight())
      DrawSurface(frame, 0, 0, frame_width, frame_height, frame_x, frame_y);
  }

  if (progressBarType != EMPTY) {
    int width = gr_get_width(progress_bar_empty_.get());
    int height = gr_get_height(progress_bar_empty_.get());

    int progress_x = (ScreenWidth() - width) / 2;
    int progress_y = GetProgressBaseline();

    // Erase behind the progress bar (in case this was a progress-only update)
    gr_color(0, 0, 0, 255);
    DrawFill(progress_x, progress_y, width, height);

    if (progressBarType == DETERMINATE) {
      float p = progressScopeStart + progress * progressScopeSize;
      int pos = static_cast<int>(p * width);

      if (rtl_locale_) {
        // Fill the progress bar from right to left.
        if (pos > 0) {
          DrawSurface(progress_bar_fill_.get(), width - pos, 0, pos, height,
                      progress_x + width - pos, progress_y);
        }
        if (pos < width - 1) {
          DrawSurface(progress_bar_empty_.get(), 0, 0, width - pos, height, progress_x, progress_y);
        }
      } else {
        // Fill the progress bar from left to right.
        if (pos > 0) {
          DrawSurface(progress_bar_fill_.get(), 0, 0, pos, height, progress_x, progress_y);
        }
        if (pos < width - 1) {
          DrawSurface(progress_bar_empty_.get(), pos, 0, width - pos, height, progress_x + pos,
                      progress_y);
        }
      }
    }
  }
}

void ScreenRecoveryUI::SetColor(UIElement e) const {
  const AlaiPalette& p = Palette();
  switch (e) {
    case UIElement::INFO:
      SetRgb(p.ink);
      break;
    case UIElement::HEADER:
      SetRgb(p.danger);
      break;
    case UIElement::MENU:
      SetRgb(p.ink);
      break;
    case UIElement::MENU_SEL_BG:
      SetRgb(p.sel_bg);
      break;
    case UIElement::MENU_SEL_BG_ACTIVE:
      SetRgb(p.amber);
      break;
    case UIElement::MENU_SEL_FG:
      SetRgb(p.sel_fg);
      break;
    case UIElement::LOG:
      SetRgb(p.ink_sec);
      break;
    case UIElement::TEXT_FILL:
      SetRgb(p.bg, 220);
      break;
    default:
      SetRgb(p.ink);
      break;
  }
}

const ScreenRecoveryUI::AlaiPalette& ScreenRecoveryUI::Palette() const {
  static constexpr AlaiPalette kOled = {
    .bg = { 0, 0, 0 },
    .ink = { 255, 255, 255 },
    .ink_sec = { 161, 161, 170 },
    .ink_ter = { 130, 130, 138 },
    .rule = { 38, 38, 41 },
    .rule_strong = { 63, 63, 70 },
    .sel_bg = { 255, 255, 255 },
    .sel_fg = { 0, 0, 0 },
    .sel_meta = { 63, 63, 70 },
    .ok = { 48, 209, 88 },
    .amber = { 255, 159, 10 },
    .danger = { 255, 69, 58 },
    .danger_fill = { 215, 0, 21 },
    .danger_fg = { 255, 255, 255 },
    .danger_meta = { 255, 212, 212 },
    .track = { 38, 38, 41 },
  };
  static constexpr AlaiPalette kPaper = {
    .bg = { 244, 243, 239 },
    .ink = { 17, 17, 17 },
    .ink_sec = { 75, 75, 80 },
    .ink_ter = { 99, 99, 104 },
    .rule = { 207, 205, 198 },
    .rule_strong = { 158, 156, 149 },
    .sel_bg = { 17, 17, 17 },
    .sel_fg = { 244, 243, 239 },
    .sel_meta = { 161, 161, 170 },
    .ok = { 21, 128, 61 },
    .amber = { 180, 83, 9 },
    .danger = { 197, 0, 0 },
    .danger_fill = { 197, 0, 0 },
    .danger_fg = { 255, 255, 255 },
    .danger_meta = { 255, 224, 224 },
    .track = { 212, 210, 202 },
  };
  return (theme_ == AlaiTheme::PAPER) ? kPaper : kOled;
}

void ScreenRecoveryUI::SetRgb(const uint8_t rgb[3], uint8_t alpha) const {
  gr_color(rgb[0], rgb[1], rgb[2], alpha);
}

void ScreenRecoveryUI::LoadAlaiAssets() {
  if (alai_assets_loaded_) return;
  alai_assets_loaded_ = true;

  auto load_alpha = [](const char* name) -> std::unique_ptr<GRSurface> {
    GRSurface* surf = nullptr;
    if (res_create_alpha_surface(name, &surf) == 0 && surf != nullptr) {
      return std::unique_ptr<GRSurface>(surf);
    }
    return nullptr;
  };
  alai_mark_ = load_alpha("alai_mark");
  alai_font_display_tex_ = load_alpha(k_alai_font_display.res_name);
  alai_font_label_tex_ = load_alpha(k_alai_font_label.res_name);
  alai_font_label_b_tex_ = load_alpha(k_alai_font_label_b.res_name);
  alai_font_mono_tex_ = load_alpha(k_alai_font_mono.res_name);
  alai_font_pct_tex_ = load_alpha(k_alai_font_pct.res_name);
}

bool ScreenRecoveryUI::HasAlaiFonts() const {
  return alai_font_display_tex_ != nullptr && alai_font_label_tex_ != nullptr &&
         alai_font_label_b_tex_ != nullptr && alai_font_mono_tex_ != nullptr;
}

void ScreenRecoveryUI::SetAlaiScreenMeta(const AlaiScreenMeta& meta) {
  std::lock_guard<std::mutex> lg(updateMutex);
  screen_meta_ = meta;
}

void ScreenRecoveryUI::ClearAlaiScreenMeta() {
  std::lock_guard<std::mutex> lg(updateMutex);
  screen_meta_ = AlaiScreenMeta{};
}

void ScreenRecoveryUI::ToggleAlaiTheme() {
  {
    std::lock_guard<std::mutex> lg(updateMutex);
    theme_ = (theme_ == AlaiTheme::OLED) ? AlaiTheme::PAPER : AlaiTheme::OLED;
    pagesIdentical = false;
  }
  Redraw();
}

bool ScreenRecoveryUI::IsAlaiPaperTheme() const {
  return theme_ == AlaiTheme::PAPER;
}

void ScreenRecoveryUI::SetInstallPackageLabel(const std::string& label) {
  std::lock_guard<std::mutex> lg(updateMutex);
  install_package_label_ = label;
}

void ScreenRecoveryUI::SelectAndShowBackgroundText(const std::vector<std::string>& locales_entries,
                                                   size_t sel) {
  SetLocale(locales_entries[sel]);
  std::vector<std::string> text_name = { "erasing_text", "error_text", "installing_text",
                                         "installing_security_text", "no_command_text" };
  std::unordered_map<std::string, std::unique_ptr<GRSurface>> surfaces;
  for (const auto& name : text_name) {
    auto text_image = LoadLocalizedBitmap(name);
    if (!text_image) {
      Print("Failed to load %s\n", name.c_str());
      return;
    }
    surfaces.emplace(name, std::move(text_image));
  }

  std::lock_guard<std::mutex> lg(updateMutex);
  gr_color(0, 0, 0, 255);
  gr_clear();

  int text_y = margin_height_;
  int text_x = margin_width_;
  int line_spacing = gr_sys_font()->char_height;  // Put some extra space between images.
  // Write the header and descriptive texts.
  SetColor(UIElement::INFO);
  std::string header = "Show background text image";
  text_y += DrawTextLine(text_x, text_y, header, true);
  std::string locale_selection = android::base::StringPrintf(
      "Current locale: %s, %zu/%zu", locales_entries[sel].c_str(), sel + 1, locales_entries.size());
  // clang-format off
  std::vector<std::string> instruction = {
    locale_selection,
    "Use volume up/down to switch locales and power to exit."
  };
  // clang-format on
  text_y += DrawWrappedTextLines(text_x, text_y, instruction);

  // Iterate through the text images and display them in order for the current locale.
  for (const auto& p : surfaces) {
    text_y += line_spacing;
    SetColor(UIElement::LOG);
    text_y += DrawTextLine(text_x, text_y, p.first, false);
    gr_color(255, 255, 255, 255);
    gr_texticon(text_x, text_y, p.second.get());
    text_y += gr_get_height(p.second.get());
  }
  // Update the whole screen.
  gr_flip();
}

void ScreenRecoveryUI::CheckBackgroundTextImages() {
  // Load a list of locales embedded in one of the resource files.
  std::vector<std::string> locales_entries = get_locales_in_png("installing_text");
  if (locales_entries.empty()) {
    Print("Failed to load locales from the resource files\n");
    return;
  }
  std::string saved_locale = locale_;
  size_t selected = 0;
  SelectAndShowBackgroundText(locales_entries, selected);

  FlushKeys();
  while (true) {
    int key = WaitKey();
    if (key == static_cast<int>(KeyError::INTERRUPTED)) break;
    if (key == KEY_POWER || key == KEY_ENTER) {
      break;
    } else if (key == KEY_UP || key == KEY_VOLUMEUP) {
      selected = (selected == 0) ? locales_entries.size() - 1 : selected - 1;
      SelectAndShowBackgroundText(locales_entries, selected);
    } else if (key == KEY_DOWN || key == KEY_VOLUMEDOWN) {
      selected = (selected == locales_entries.size() - 1) ? 0 : selected + 1;
      SelectAndShowBackgroundText(locales_entries, selected);
    }
  }

  SetLocale(saved_locale);
}

int ScreenRecoveryUI::ScreenWidth() const {
  return gr_fb_width();
}

int ScreenRecoveryUI::ScreenHeight() const {
  return gr_fb_height();
}

void ScreenRecoveryUI::DrawSurface(const GRSurface* surface, int sx, int sy, int w, int h, int dx,
                                   int dy) const {
  gr_blit(surface, sx, sy, w, h, dx, dy);
}

int ScreenRecoveryUI::DrawHorizontalRule(int y) const {
  const int pad_x = std::max(margin_width_ + kMenuIndent, ScreenWidth() / 18);
  gr_color(38, 44, 59, 255);
  gr_fill(pad_x, y + 6, ScreenWidth() - pad_x, y + 8);
  return 14;
}

void ScreenRecoveryUI::DrawHighlightBar(int x, int y, int width, int height) const {
  gr_fill(x, y, x + width, y + height);
}

void ScreenRecoveryUI::DrawFill(int x, int y, int w, int h) const {
  gr_fill(x, y, x + w, y + h);
}

void ScreenRecoveryUI::DrawTextIcon(int x, int y, const GRSurface* surface) const {
  gr_texticon(x, y, surface);
}

int ScreenRecoveryUI::DrawTextLine(int x, int y, const std::string& line, bool bold) const {
  gr_text(gr_sys_font(), x, y, line.c_str(), bold);
  return char_height_ + 4;
}

int ScreenRecoveryUI::DrawTextLines(int x, int y, const std::vector<std::string>& lines) const {
  int offset = 0;
  for (const auto& line : lines) {
    offset += DrawTextLine(x, y + offset, line, false);
  }
  return offset;
}

int ScreenRecoveryUI::DrawWrappedTextLines(int x, int y,
                                           const std::vector<std::string>& lines) const {
  // Keep symmetrical margins based on the given offset (i.e. x).
  size_t text_cols = (ScreenWidth() - x * 2) / char_width_;
  int offset = 0;
  for (const auto& line : lines) {
    size_t next_start = 0;
    while (next_start < line.size()) {
      std::string sub = line.substr(next_start, text_cols + 1);
      if (sub.size() <= text_cols) {
        next_start += sub.size();
      } else {
        // Line too long and must be wrapped to text_cols columns.
        size_t last_space = sub.find_last_of(" \t\n");
        if (last_space == std::string::npos) {
          // No space found, just draw as much as we can.
          sub.resize(text_cols);
          next_start += text_cols;
        } else {
          sub.resize(last_space);
          next_start += last_space + 1;
        }
      }
      offset += DrawTextLine(x, y + offset, sub, false);
    }
  }
  return offset;
}

void ScreenRecoveryUI::SetTitle(const std::vector<std::string>& lines) {
  title_lines_ = lines;
}

std::vector<std::string> ScreenRecoveryUI::GetMenuHelpMessage() const {
  // clang-format off
  static std::vector<std::string> REGULAR_HELP{
    "Use volume up/down and power.",
  };
  static std::vector<std::string> LONG_PRESS_HELP{
    "Any button cycles highlight.",
    "Long-press activates.",
  };
  // clang-format on
  return HasThreeButtons() ? REGULAR_HELP : LONG_PRESS_HELP;
}

void ScreenRecoveryUI::DrawAlaiTopBar(int x, int y, int w, int& out_rule_y) const {
  const AlaiPalette& p = Palette();
  const float scale = std::clamp(static_cast<float>(w) / 952.0f, 0.55f, 1.35f);
  const float mono_s = 1.05f * scale;
  const int row_h = std::max(20, static_cast<int>(k_alai_font_mono.line_height * mono_s));

  std::string clk = ReadClockText();
  SetRgb(p.ink);
  DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), x, y, clk, mono_s);

  std::string slot_part;
  if (android::base::GetBoolProperty("ro.build.ab_update", false)) {
    std::string slot = android::base::GetProperty("ro.boot.slot_suffix", "");
    if (android::base::StartsWith(slot, "_")) slot.erase(0, 1);
    if (!slot.empty()) {
      slot_part = "SLOT " + ToUpperAscii(slot);
    }
  }
  bool charging = false;
  int bat_pct = -1;
  std::string bat_str = ReadBatteryText(charging, bat_pct);
  std::string chg_part = charging ? " CHG" : "";
  std::string sep_part = (!slot_part.empty() && !bat_str.empty()) ? "  /  " : "";

  int total_w = 0;
  total_w += MeasureAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), slot_part, mono_s);
  total_w += MeasureAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), sep_part, mono_s);
  total_w += MeasureAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), bat_str, mono_s);
  total_w += MeasureAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), chg_part, mono_s);

  int rx = x + w - total_w;
  if (!slot_part.empty()) {
    SetRgb(p.ink_ter);
    rx += DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), rx, y, slot_part, mono_s);
  }
  if (!sep_part.empty()) {
    SetRgb(p.rule_strong);
    rx += DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), rx, y, sep_part, mono_s);
  }
  if (!bat_str.empty()) {
    SetRgb((!charging && bat_pct >= 0 && bat_pct <= 15) ? p.danger : p.ink);
    rx += DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), rx, y, bat_str, mono_s);
  }
  if (!chg_part.empty()) {
    SetRgb(p.ok);
    DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), rx, y, chg_part, mono_s);
  }

  out_rule_y = y + row_h + std::max(10, static_cast<int>(18.0f * scale));
  SetRgb(p.rule);
  gr_fill(x, out_rule_y, x + w, out_rule_y + std::max(1, static_cast<int>(2.0f * scale)));
}

void ScreenRecoveryUI::DrawAlaiEyebrow(int x, int y, float scale, const std::string& text,
                                       int status_dot, bool show_mark) const {
  const AlaiPalette& p = Palette();
  int cx = x;
  const float mono_s = 0.96f * scale;
  const int line_h = std::max(18, static_cast<int>(k_alai_font_mono.line_height * mono_s));
  if (show_mark && alai_mark_) {
    int msz = std::max(18, static_cast<int>(34.0f * scale));
    int my = y + (line_h - msz) / 2;
    SetRgb(p.ink);
    gr_blit_alpha_scaled(alai_mark_.get(), 0, 0, alai_mark_->width, alai_mark_->height, cx, my,
                         msz, msz);
    cx += msz + std::max(8, static_cast<int>(14.0f * scale));
  }
  if (status_dot != 0) {
    const uint8_t* col = p.ink;
    if (status_dot == 2) col = p.ok;
    else if (status_dot == 3) col = p.amber;
    else if (status_dot == 4) col = p.danger;
    int r = std::max(3, static_cast<int>(5.0f * scale));
    SetRgb(col);
    gr_circle(cx + r, y + line_h / 2, r);
    cx += r * 2 + std::max(8, static_cast<int>(14.0f * scale));
  }
  SetRgb(p.ink_sec);
  DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), cx, y, text, mono_s, 2.4f * scale);
}

int ScreenRecoveryUI::DrawAlaiLedger(
    int x, int y, int w, float scale,
    const std::vector<std::pair<std::string, std::string>>& rows) const {
  if (rows.empty()) return y;
  const AlaiPalette& p = Palette();
  const float mono_k_s = 0.95f * scale;
  const float mono_v_s = 1.00f * scale;
  const int row_step = std::max(24, static_cast<int>(40.0f * scale));
  const int label_col = std::max(120, std::min(w / 3, static_cast<int>(240.0f * scale)));
  const int val_max_w = std::max(80, w - label_col);

  int cy = y;
  for (const auto& kv : rows) {
    SetRgb(p.ink_ter);
    DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), x, cy,
                 FitAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), kv.first, mono_k_s,
                             label_col - 12),
                 mono_k_s);
    SetRgb(p.ink);
    DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), x + label_col, cy,
                 FitAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), kv.second, mono_v_s,
                             val_max_w),
                 mono_v_s);
    cy += row_step;
  }
  cy += std::max(6, static_cast<int>(10.0f * scale));
  SetRgb(p.rule);
  gr_fill(x, cy, x + w, cy + std::max(1, static_cast<int>(2.0f * scale)));
  return cy;
}

void ScreenRecoveryUI::DrawAlaiFooter(int x, int w, int h, float scale, const std::string& left,
                                      const std::string& right) const {
  const AlaiPalette& p = Palette();
  const int bottom_pad = std::max(margin_height_ / 2, static_cast<int>(44.0f * scale));
  const int footer_h = std::max(46, static_cast<int>(74.0f * scale));
  const int fy = h - bottom_pad - footer_h;
  const float mono_s = 0.90f * scale;
  const float track = 1.4f * scale;

  SetRgb(p.rule);
  gr_fill(x, fy, x + w, fy + std::max(1, static_cast<int>(2.0f * scale)));
  const int ty = fy + std::max(12, static_cast<int>(24.0f * scale));
  SetRgb(p.ink_sec);
  DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), x, ty, left, mono_s, track);
  if (!right.empty()) {
    int rw = MeasureAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), right, mono_s, track);
    SetRgb(p.ink_ter);
    DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), x + w - rw, ty, right, mono_s, track);
  }
}

void ScreenRecoveryUI::DrawAlaiProgressScreenLocked() {
  const AlaiPalette& p = Palette();
  const int w = ScreenWidth();
  const int h = ScreenHeight();
  const int px = std::max(margin_width_ + 16, static_cast<int>(w * 0.059f));
  const int cw = std::max(120, w - px * 2);
  const float scale = std::clamp(std::min(static_cast<float>(w) / 1080.0f,
                                          static_cast<float>(h) / 2400.0f),
                                 0.48f, 1.35f);

  menu_hit_rects_.clear();
  back_hit_rect_ = HitRect{};
  alai_row_h_.store(0, std::memory_order_relaxed);
  alai_vis_count_ = 0;

  SetRgb(p.bg);
  gr_clear();

  int rule_y = 0;
  const int top_y = margin_height_ + std::max(12, static_cast<int>(16.0f * scale));
  DrawAlaiTopBar(px, top_y, cw, rule_y);

  int y = rule_y + std::max(28, static_cast<int>(64.0f * scale));

  const bool is_det = (progressBarType == DETERMINATE);
  const bool is_indet = (progressBarType == INDETERMINATE);
  const float frac = is_det
                         ? std::clamp(progressScopeStart + progress * progressScopeSize, 0.0f, 1.0f)
                         : 0.0f;
  const int pct_int = static_cast<int>(std::lround(frac * 100.0f));
  const bool is_error = (current_icon_ == ERROR);
  const bool is_complete =
      (current_icon_ == INSTALLING_UPDATE && is_det && pct_int >= 100 &&
       (max_stage <= 0 || stage >= max_stage));

  std::string eyebrow = "ALAI CLO RECOVERY";
  std::string heading = "Ready";
  std::string phase_label;
  std::string status_label = "idle";
  int dot = 1;
  switch (current_icon_) {
    case INSTALLING_UPDATE:
      if (is_complete) {
        eyebrow = "OTA UPDATE  /  COMPLETE";
        heading = "Update installed";
        phase_label = (max_stage == 2) ? "2/2 - finalized" : "finalized";
        status_label = "complete";
        dot = 2;
      } else if (max_stage == 2 && stage == 1) {
        eyebrow = "OTA UPDATE  /  STEP 1 OF 2";
        heading = "Installing update";
        phase_label = "1/2 - writing payload";
        status_label = "transferring partitions";
        dot = 1;
      } else if (max_stage == 2 && stage == 2) {
        eyebrow = "OTA UPDATE  /  STEP 2 OF 2";
        heading = "Finalizing update";
        phase_label = "2/2 - post-install & verify";
        status_label = "updating boot metadata";
        dot = 1;
      } else if (max_stage > 0 && stage >= 0) {
        eyebrow = android::base::StringPrintf("OTA UPDATE  /  STAGE %d OF %d", stage, max_stage);
        heading = "Installing update";
        phase_label = android::base::StringPrintf("%d/%d - applying update", stage, max_stage);
        status_label = "writing payload";
        dot = 1;
      } else if (is_indet) {
        eyebrow = "OTA UPDATE  /  PREPARING";
        heading = "Reading update package";
        phase_label = "starting updater";
        status_label = "reading payload headers";
        dot = 1;
      } else {
        eyebrow = "OTA UPDATE  /  SIDELOAD";
        heading = "Installing update";
        status_label = "writing payload";
        dot = 1;
      }
      break;
    case ERASING:
      eyebrow = "STORAGE MAINTENANCE";
      heading = "Erasing data";
      status_label = "formatting partition";
      dot = 4;
      break;
    case ERROR:
      eyebrow = "OPERATION FAILED";
      heading = is_det ? "Installation aborted" : "Error";
      if (max_stage > 0 && stage > 0) {
        phase_label = android::base::StringPrintf("%d/%d - stopped", stage, max_stage);
      }
      status_label = "aborted";
      dot = 4;
      break;
    case NO_COMMAND:
      eyebrow = "RECOVERY STANDBY";
      heading = "No command";
      status_label = "hold pwr + vol up";
      dot = 3;
      break;
    case NONE:
      break;
  }

  DrawAlaiEyebrow(px, y, scale, eyebrow, dot, true);
  y += std::max(56, static_cast<int>(128.0f * scale));

  const bool show_pct_hero = is_det && (alai_font_pct_tex_ != nullptr);
  const bool show_indet_preparing = is_indet && (current_icon_ == INSTALLING_UPDATE);
  if (show_pct_hero) {
    std::string num = std::to_string(pct_int);
    float ps = scale * 0.98f;
    float p_track = -8.0f * ps;
    SetRgb(p.ink);
    int nw = DrawAlaiText(k_alai_font_pct, alai_font_pct_tex_.get(), px - static_cast<int>(6 * ps),
                          y, num, ps, p_track, true);
    SetRgb(p.ink_ter);
    DrawAlaiText(k_alai_font_pct, alai_font_pct_tex_.get(), px + nw + static_cast<int>(6 * ps),
                 y + static_cast<int>(20 * ps), "%", ps * 0.40f, 0.0f, true);
    y += static_cast<int>(k_alai_font_pct.line_height * ps * 0.94f);
  } else {
    float ds = scale * 0.96f;
    const std::string hero_text = show_indet_preparing ? "Preparing" : heading;
    SetRgb(dot == 4 ? p.danger : p.ink);
    DrawAlaiText(k_alai_font_display, alai_font_display_tex_.get(), px, y, hero_text, ds,
                 -3.6f * ds);
    y += static_cast<int>(k_alai_font_display.line_height * ds * 1.18f);
  }

  // Flat razor-crisp progress rule (no glow, no gradient).
  if (progressBarType != EMPTY) {
    int bar_h = std::max(4, static_cast<int>(8.0f * scale));
    const uint8_t* fill_col = is_error ? p.danger : (is_complete ? p.ok : p.ink);
    SetRgb(p.track);
    gr_fill(px, y, px + cw, y + bar_h);
    if (is_det) {
      int fw = static_cast<int>(std::lround(cw * frac));
      if (fw > 0) {
        SetRgb(fill_col);
        gr_fill(px, y, px + fw, y + bar_h);
      }
    } else {
      int seg_w = std::max(48, cw / 4);
      int travel = std::max(1, cw - seg_w);
      double t = std::fmod(indeterminate_phase_, 2.0);
      double norm = (t <= 1.0) ? t : (2.0 - t);
      int sx = px + static_cast<int>(norm * travel);
      SetRgb(p.ink);
      gr_fill(sx, y, sx + seg_w, y + bar_h);
    }
    y += bar_h + std::max(14, static_cast<int>(26.0f * scale));

    // Flat Swiss step hairline rail for multi-stage installs (e.g. Step 1/2 & Step 2/2).
    if (max_stage >= 2 && max_stage <= 4 && stage >= 1 && stage <= max_stage) {
      const int gap = std::max(12, static_cast<int>(24.0f * scale));
      const int seg_w = std::max(60, (cw - gap * (max_stage - 1)) / max_stage);
      const int rail_h = std::max(2, static_cast<int>(3.0f * scale));
      const float rail_s = 0.80f * scale;
      const float rail_track = 1.6f * scale;
      const int label_y = y + rail_h + std::max(8, static_cast<int>(14.0f * scale));
      for (int i = 1; i <= max_stage; ++i) {
        const int sx = px + (i - 1) * (seg_w + gap);
        const bool seg_done = is_complete || (i < stage);
        const bool seg_err = is_error && (i == stage);
        const bool seg_active = !is_error && !is_complete && (i == stage);
        const uint8_t* seg_col = seg_done
                                     ? p.ok
                                     : (seg_err ? p.danger : (seg_active ? p.ink : p.rule));
        const uint8_t* txt_col = seg_done
                                     ? p.ok
                                     : (seg_err ? p.danger : (seg_active ? p.ink : p.ink_ter));
        SetRgb(seg_col);
        gr_fill(sx, y, sx + seg_w, y + rail_h);

        std::string seg_name;
        if (max_stage == 2) {
          seg_name = (i == 1) ? "01 TRANSFER" : "02 FINALIZE";
        } else {
          seg_name = android::base::StringPrintf("%02d STEP", i);
        }
        std::string seg_state;
        if (seg_done) {
          seg_state = "DONE";
        } else if (seg_err) {
          seg_state = "STOPPED";
        } else if (is_error && i > stage) {
          seg_state = "SKIPPED";
        } else if (seg_active && is_det) {
          seg_state = android::base::StringPrintf("%d%%", pct_int);
        } else if (seg_active) {
          seg_state = "ACTIVE";
        } else {
          seg_state = "PENDING";
        }

        const int st_w = MeasureAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), seg_state,
                                         rail_s, rail_track);
        const int name_max_w = std::max(24, seg_w - st_w - std::max(8, static_cast<int>(12.0f * scale)));
        SetRgb(txt_col);
        DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), sx, label_y,
                     FitAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), seg_name, rail_s,
                                 name_max_w, rail_track),
                     rail_s, rail_track);
        if (st_w < seg_w - 20) {
          DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), sx + seg_w - st_w, label_y,
                       seg_state, rail_s, rail_track);
        }
      }
      y = label_y + static_cast<int>(k_alai_font_mono.line_height * rail_s) +
          std::max(16, static_cast<int>(30.0f * scale));
    } else {
      y += std::max(8, static_cast<int>(18.0f * scale));
    }
  }

  if (show_pct_hero || show_indet_preparing) {
    float ls = scale * 0.95f;
    SetRgb(is_error ? p.danger : p.ink);
    DrawAlaiText(k_alai_font_label_b, alai_font_label_b_tex_.get(), px, y, heading, ls,
                 -0.8f * ls);
    y += static_cast<int>(k_alai_font_label_b.line_height * ls) +
         std::max(14, static_cast<int>(22.0f * scale));
    SetRgb(is_error ? p.danger : p.rule);
    gr_fill(px, y, px + cw, y + std::max(1, static_cast<int>(2.0f * scale)));
    y += std::max(16, static_cast<int>(28.0f * scale));
  }

  std::vector<std::pair<std::string, std::string>> ledger;
  if (!install_package_label_.empty()) {
    ledger.emplace_back("PACKAGE", install_package_label_);
  }
  if (android::base::GetBoolProperty("ro.build.ab_update", false)) {
    std::string slot = android::base::GetProperty("ro.boot.slot_suffix", "");
    if (android::base::StartsWith(slot, "_")) slot.erase(0, 1);
    if (!slot.empty()) {
      std::string next_slot = (slot == "a") ? "b" : "a";
      std::string suffix = is_complete ? " (next boot)"
                                       : (is_error ? " (unchanged)" : " (inactive)");
      ledger.emplace_back("TARGET", "slot " + next_slot + suffix);
    }
  }
  if (!phase_label.empty()) {
    ledger.emplace_back("PHASE", phase_label);
  }
  ledger.emplace_back("STATUS", status_label);
  y = DrawAlaiLedger(px, y, cw, scale, ledger);

  const int footer_reserve =
      std::max(margin_height_ / 2, static_cast<int>(44.0f * scale)) +
      std::max(46, static_cast<int>(74.0f * scale)) + std::max(16, static_cast<int>(24.0f * scale));
  const int log_bottom = h - footer_reserve;
  const int log_top = y + std::max(28, static_cast<int>(56.0f * scale));
  if (text_ != nullptr && log_bottom > log_top + 40) {
    SetRgb(p.ink_ter);
    DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), px, log_top, "CONSOLE",
                 0.88f * scale, 2.2f * scale);
    const float log_s = 0.96f * scale;
    const int log_step = std::max(22, static_cast<int>(38.0f * scale));
    const int ly_min = log_top + std::max(26, static_cast<int>(42.0f * scale));
    int row = static_cast<int>(text_row_);
    std::vector<std::string> visible;
    for (size_t count = 0; count < text_rows_; ++count) {
      std::string line = text_[row] ? std::string(text_[row]) : "";
      if (!line.empty()) visible.push_back(line);
      --row;
      if (row < 0) row = static_cast<int>(text_rows_) - 1;
      if (static_cast<int>(visible.size()) * log_step >= (log_bottom - ly_min)) break;
    }
    std::reverse(visible.begin(), visible.end());
    int ly = ly_min;
    for (size_t idx = 0; idx < visible.size(); ++idx) {
      if (ly + log_step > log_bottom) break;
      const std::string& line = visible[idx];
      const bool line_err = (line.find("Error") != std::string::npos ||
                             line.find("error:") != std::string::npos ||
                             line.find("aborted") != std::string::npos ||
                             line.find("Aborted") != std::string::npos ||
                             line.find("failed") != std::string::npos);
      const bool line_ok = (line.find("status 0") != std::string::npos);
      if (line_err) {
        SetRgb(p.danger);
      } else if (line_ok) {
        SetRgb(p.ok);
      } else if (idx + 1 == visible.size()) {
        SetRgb(p.ink);
      } else {
        SetRgb(p.ink_sec);
      }
      DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), px, ly,
                   FitAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), line, log_s, cw),
                   log_s);
      ly += log_step;
    }
  }

  std::string f_left = (current_icon_ == NO_COMMAND)
                           ? "HOLD PWR + VOL UP"
                           : (is_error ? "CHECK LOGS"
                                       : (is_complete ? "INSTALL COMPLETE" : "OPERATION ACTIVE"));
  std::string f_right = (is_error || is_complete) ? "PRESS PWR" : "DO NOT POWER OFF";
  DrawAlaiFooter(px, cw, h, scale, f_left, f_right);
}

void ScreenRecoveryUI::DrawAlaiMenuScreenLocked(const std::vector<std::string>& /*help_message*/) {
  const AlaiPalette& p = Palette();
  const int w = ScreenWidth();
  const int h = ScreenHeight();
  const int px = std::max(margin_width_ + 16, static_cast<int>(w * 0.059f));
  const int cw = std::max(120, w - px * 2);
  const float scale = std::clamp(std::min(static_cast<float>(w) / 1080.0f,
                                          static_cast<float>(h) / 2400.0f),
                                 0.48f, 1.35f);

  menu_hit_rects_.clear();
  back_hit_rect_ = HitRect{};
  alai_row_h_.store(0, std::memory_order_relaxed);
  alai_vis_count_ = 0;

  SetRgb(p.bg);
  gr_clear();

  int rule_y = 0;
  const int top_y = margin_height_ + std::max(12, static_cast<int>(16.0f * scale));
  DrawAlaiTopBar(px, top_y, cw, rule_y);

  const int footer_reserve =
      std::max(margin_height_ / 2, static_cast<int>(44.0f * scale)) +
      std::max(46, static_cast<int>(74.0f * scale)) + std::max(14, static_cast<int>(20.0f * scale));
  const int content_bottom = h - footer_reserve;

  // Derive screen metadata gracefully when called from generic ShowMenu() flows.
  std::string eyebrow = screen_meta_.eyebrow;
  std::string headline = screen_meta_.headline;
  std::string subcopy = screen_meta_.subcopy;
  std::string back_label = screen_meta_.back_label;
  std::vector<std::pair<std::string, std::string>> ledger = screen_meta_.ledger;
  int status_dot = screen_meta_.status_dot;
  bool show_mark = screen_meta_.show_mark;
  bool danger_rule = screen_meta_.danger_rule;

  TextMenu* text_menu =
      (menu_ && menu_->IsTextMenu()) ? static_cast<TextMenu*>(menu_.get()) : nullptr;
  if (headline.empty()) {
    if (text_menu && !text_menu->text_headers().empty()) {
      headline = text_menu->text_headers()[0];
      if (text_menu->text_headers().size() > 1) {
        subcopy = text_menu->text_headers()[1];
      }
      if (eyebrow.empty()) {
        eyebrow = "ALAI CLO  /  RECOVERY";
      }
      show_mark = false;
    } else if (!title_lines_.empty()) {
      eyebrow = "ALAI CLO  /  ANDROID 17";
      headline = fastbootd_logo_enabled_ ? "Fastbootd" : "Recovery";
      if (fastbootd_logo_enabled_) status_dot = 3;
      for (size_t i = 1; i < title_lines_.size() && ledger.size() < 6; ++i) {
        const std::string& line = title_lines_[i];
        size_t pos = line.find(" - ");
        if (pos == std::string::npos) pos = line.find(": ");
        if (pos != std::string::npos) {
          std::string k = ToUpperAscii(android::base::Trim(line.substr(0, pos)));
          std::string v = android::base::Trim(line.substr(pos + (line[pos] == ':' ? 2 : 3)));
          ledger.emplace_back(k, v);
        } else {
          ledger.emplace_back("INFO", line);
        }
      }
    } else {
      eyebrow = "ALAI CLO  /  ANDROID 17";
      headline = "Recovery";
    }
  }

  int y = rule_y + std::max(24, static_cast<int>(54.0f * scale));
  if (!back_label.empty()) {
    const float back_s = 1.00f * scale;
    const int bh = std::max(38, static_cast<int>(56.0f * scale));
    SetRgb(p.ink_sec);
    int bw = DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), px, y, back_label, back_s,
                          1.8f * scale);
    back_hit_rect_ = HitRect{ std::max(0, px - 16), std::max(0, y - 16),
                              std::min(w, px + bw + 40), std::min(h, y + bh) };
    y += std::max(36, static_cast<int>(68.0f * scale));
  } else if (!eyebrow.empty()) {
    DrawAlaiEyebrow(px, y, scale, eyebrow, status_dot, show_mark);
    y += std::max(32, static_cast<int>(62.0f * scale));
  }

  if (status_dot == 4 && !back_label.empty() && !eyebrow.empty()) {
    DrawAlaiEyebrow(px, y, scale, eyebrow, status_dot, false);
    y += std::max(28, static_cast<int>(56.0f * scale));
  }

  // Tight-tracked display headline (auto-fits width).
  float disp_s = 0.98f * scale;
  float disp_track = -3.8f * disp_s;
  int disp_w = MeasureAlaiText(k_alai_font_display, alai_font_display_tex_.get(), headline, disp_s,
                               disp_track);
  if (disp_w > cw && disp_w > 0) {
    disp_s *= static_cast<float>(cw) / static_cast<float>(disp_w);
    disp_track = -3.8f * disp_s;
  }
  SetRgb(p.ink);
  DrawAlaiText(k_alai_font_display, alai_font_display_tex_.get(),
               px - static_cast<int>(3.0f * disp_s), y, headline, disp_s, disp_track);
  y += static_cast<int>(k_alai_font_display.line_height * disp_s) +
       std::max(10, static_cast<int>(16.0f * scale));

  if (!subcopy.empty()) {
    const float sub_s = 0.72f * scale;
    SetRgb(danger_rule ? p.danger : p.ink_sec);
    DrawAlaiText(k_alai_font_label, alai_font_label_tex_.get(), px, y,
                 FitAlaiText(k_alai_font_label, alai_font_label_tex_.get(), subcopy, sub_s, cw),
                 sub_s);
    y += static_cast<int>(k_alai_font_label.line_height * sub_s) +
         std::max(12, static_cast<int>(24.0f * scale));
  }

  SetRgb(danger_rule ? p.danger : p.rule_strong);
  gr_fill(px, y, px + cw,
          y + std::max(danger_rule ? 2 : 1, static_cast<int>((danger_rule ? 3.0f : 2.0f) * scale)));
  y += std::max(12, static_cast<int>(24.0f * scale));

  if (!ledger.empty()) {
    y = DrawAlaiLedger(px, y, cw, scale, ledger);
    y += std::max(24, static_cast<int>(54.0f * scale));
  }

  if (text_menu != nullptr) {
    size_t count = text_menu->ItemsCount();
    std::string sec_hdr = "ACTIONS";
    std::string overflow_str;
    if (text_menu->ItemsOverflow(&overflow_str)) {
      sec_hdr = android::base::StringPrintf("ACTIONS  /  %zu OF %zu", text_menu->selection() + 1,
                                            count);
    }
    SetRgb(p.ink_ter);
    DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), px, y, sec_hdr, 0.88f * scale,
                 2.4f * scale);
    y += std::max(22, static_cast<int>(38.0f * scale));
    SetRgb(p.rule_strong);
    gr_fill(px, y, px + cw, y + std::max(1, static_cast<int>(2.0f * scale)));

    const int avail_h = std::max(60, content_bottom - y - std::max(16, static_cast<int>(28.0f * scale)));
    const int min_row_h = std::max(48, static_cast<int>(76.0f * scale));
    const int target_row_h = std::max(min_row_h, static_cast<int>((count <= 4 ? 148.0f : 134.0f) * scale));
    const int max_vis_rows = std::max(1, avail_h / min_row_h);
    const size_t vis_count = std::min(count, static_cast<size_t>(max_vis_rows));
    const int row_h = std::clamp(avail_h / static_cast<int>(vis_count), min_row_h, target_row_h);

    size_t start_idx = text_menu->MenuStart();
    if (text_menu->selection() < start_idx) {
      start_idx = text_menu->selection();
    } else if (text_menu->selection() >= start_idx + vis_count) {
      start_idx = text_menu->selection() - vis_count + 1;
    }
    text_menu->SetMenuStart(start_idx);
    alai_row_h_.store(row_h, std::memory_order_relaxed);
    alai_vis_count_ = vis_count;
    size_t end_idx = std::min(count, start_idx + vis_count);

    const float idx_s = 0.96f * scale;
    const float lbl_s = 0.96f * scale;
    const float tr_s = 0.96f * scale;
    const int idx_w = std::max(48, static_cast<int>(92.0f * scale));
    const int radius = std::max(2, static_cast<int>(4.0f * scale));
    const int sel_pad_x = std::max(8, static_cast<int>(14.0f * scale));
    const int sel_pad_y = std::max(2, static_cast<int>(4.0f * scale));
    const bool long_press = IsLongPress();

    for (size_t i = start_idx; i < end_idx; ++i) {
      bool sel = (i == text_menu->selection());
      bool is_danger = (i < screen_meta_.row_meta.size()) && screen_meta_.row_meta[i].danger;
      std::string idx_txt = (i < screen_meta_.row_meta.size() &&
                             !screen_meta_.row_meta[i].index.empty())
                                ? screen_meta_.row_meta[i].index
                                : android::base::StringPrintf("%02zu", i + 1);
      std::string tr_txt = (i < screen_meta_.row_meta.size())
                               ? screen_meta_.row_meta[i].trailing
                               : "";
      if (sel && tr_txt.empty()) {
        tr_txt = long_press ? "HOLD" : "ENTER";
      }

      const uint8_t* fg = p.ink;
      const uint8_t* meta_fg = p.ink_ter;
      if (sel) {
        SetRgb(is_danger ? p.danger_fill : (long_press ? p.amber : p.sel_bg));
        gr_rounded_fill(px - sel_pad_x, y + sel_pad_y, px + cw + sel_pad_x, y + row_h - sel_pad_y,
                        radius);
        fg = is_danger ? p.danger_fg : p.sel_fg;
        meta_fg = is_danger ? p.danger_meta : p.sel_meta;
      } else if (is_danger) {
        fg = p.danger;
        meta_fg = p.danger;
      }

      int idx_lh = static_cast<int>(k_alai_font_mono.line_height * idx_s);
      int lbl_lh = static_cast<int>(k_alai_font_label.line_height * lbl_s);
      int tr_lh = static_cast<int>(k_alai_font_mono.line_height * tr_s);
      int tr_w = MeasureAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), tr_txt, tr_s,
                                 1.4f * scale);
      int lbl_max_w = std::max(60, cw - idx_w - tr_w - std::max(16, static_cast<int>(28.0f * scale)));

      int text_in_x = sel ? (px + static_cast<int>(10.0f * scale)) : px;
      SetRgb(meta_fg);
      DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), text_in_x, y + (row_h - idx_lh) / 2,
                   idx_txt, idx_s);

      const AlaiFontMetrics& lfm = sel ? k_alai_font_label_b : k_alai_font_label;
      const GRSurface* ltex = sel ? alai_font_label_b_tex_.get() : alai_font_label_tex_.get();
      std::string row_label = android::base::Trim(text_menu->TextItem(i));
      SetRgb(fg);
      DrawAlaiText(lfm, ltex, px + idx_w, y + (row_h - lbl_lh) / 2,
                   FitAlaiText(lfm, ltex, row_label, lbl_s, lbl_max_w, -0.7f * lbl_s), lbl_s,
                   -0.7f * lbl_s);

      if (!tr_txt.empty()) {
        int tx = px + cw - tr_w - (sel ? static_cast<int>(10.0f * scale) : 0);
        SetRgb(sel ? fg : meta_fg);
        DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), tx, y + (row_h - tr_lh) / 2,
                     tr_txt, tr_s, 1.4f * scale);
      }

      if (!sel) {
        SetRgb(p.rule);
        gr_fill(px, y + row_h - 1, px + cw, y + row_h + (scale >= 0.9f ? 1 : 0));
      }

      menu_hit_rects_.emplace_back(
          i, HitRect{ std::max(0, px - sel_pad_x), y, std::min(w, px + cw + sel_pad_x), y + row_h });
      y += row_h;
    }
  } else if (menu_) {
    // GraphicMenu fallback.
    y += menu_->DrawHeader(px, y);
    y += menu_->DrawItems(px, y, w, IsLongPress());
  }

  // Optional note block (e.g. Fastbootd tip on Reboot submenu).
  if (!screen_meta_.note_lines.empty() && y + 110 < content_bottom) {
    int ny = y + std::max(28, static_cast<int>(56.0f * scale));
    SetRgb(p.ink_ter);
    DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), px, ny, "NOTE", 0.88f * scale,
                 2.4f * scale);
    ny += std::max(22, static_cast<int>(40.0f * scale));
    float note_s = 0.66f * scale;
    int note_step = std::max(20, static_cast<int>(36.0f * scale));
    for (const auto& nl : screen_meta_.note_lines) {
      if (ny + note_step > content_bottom) break;
      SetRgb(p.ink_sec);
      DrawAlaiText(k_alai_font_label, alai_font_label_tex_.get(), px, ny,
                   FitAlaiText(k_alai_font_label, alai_font_label_tex_.get(), nl, note_s, cw),
                   note_s);
      ny += note_step;
    }
  } else if (text_ != nullptr && y + 100 < content_bottom) {
    // Raw minimal terminal console log (shown only when log lines exist).
    const float log_s = 0.94f * scale;
    const int log_step = std::max(20, static_cast<int>(34.0f * scale));
    std::vector<std::string> recent;
    int row = static_cast<int>(text_row_);
    for (size_t count = 0; count < text_rows_; ++count) {
      std::string line = text_[row] ? std::string(text_[row]) : "";
      if (!line.empty()) recent.push_back(line);
      --row;
      if (row < 0) row = static_cast<int>(text_rows_) - 1;
      if (recent.size() >= 6) break;
    }
    if (!recent.empty()) {
      std::reverse(recent.begin(), recent.end());
      int ly = y + std::max(28, static_cast<int>(56.0f * scale));
      SetRgb(p.ink_ter);
      DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), px, ly, "LOG", 0.88f * scale,
                   2.4f * scale);
      ly += std::max(22, static_cast<int>(38.0f * scale));
      for (const auto& line : recent) {
        if (ly + log_step > content_bottom) break;
        SetRgb(p.ink_sec);
        DrawAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), px, ly,
                     FitAlaiText(k_alai_font_mono, alai_font_mono_tex_.get(), line, log_s, cw),
                     log_s);
        ly += log_step;
      }
    }
  }

  std::string f_left = screen_meta_.footer_left;
  if (f_left.empty()) {
    f_left = HasThreeButtons() ? "VOL +/-  MOVE     PWR  SELECT"
                               : "BUTTON  MOVE     HOLD  SELECT";
  }
  std::string f_right = screen_meta_.footer_right;
  if (f_right.empty()) {
    f_right = IsDirectTapSupported() ? "TOUCH ON" : "";
  }
  DrawAlaiFooter(px, cw, h, scale, f_left, f_right);
}

int ScreenRecoveryUI::HandleMenuTapLocked(int x, int y, int /*selected*/, bool& activate_out,
                                          bool& back_out) const {
  activate_out = false;
  back_out = false;
  if (back_hit_rect_.contains(x, y)) {
    back_out = true;
    return -1;
  }
  for (const auto& entry : menu_hit_rects_) {
    if (entry.second.contains(x, y)) {
      // Single tap selects and confirms immediately, matching LineageOS and AviumUI.
      activate_out = true;
      return static_cast<int>(entry.first);
    }
  }
  return -1;
}

// Redraws everything on the screen. Does not flip pages. Should only be called with updateMutex
// locked.
void ScreenRecoveryUI::draw_screen_locked() {
  if (!show_text) {
    if (!IsWearable() && HasAlaiFonts()) {
      DrawAlaiProgressScreenLocked();
      return;
    }
    draw_background_locked();
    draw_foreground_locked();
    return;
  }

  if (!IsWearable() && HasAlaiFonts() && menu_ != nullptr) {
    DrawAlaiMenuScreenLocked(GetMenuHelpMessage());
    return;
  }

  // Sideload and menu installs run with the log showing (show_text == true, menu_ == nullptr),
  // where stock draws no logo or progress bar. Route non-file-viewer log screens to the Alai
  // progress screen so live install progress remains visible.
  if (!IsWearable() && HasAlaiFonts() && menu_ == nullptr && text_ != file_viewer_text_) {
    DrawAlaiProgressScreenLocked();
    return;
  }

  const AlaiPalette& p = Palette();
  SetRgb(p.bg);
  gr_clear();

  draw_menu_and_text_buffer_locked(menu_ ? GetMenuHelpMessage() : std::vector<std::string>{});
}

// Draws the menu and text buffer on the screen. Should only be called with updateMutex locked.
void ScreenRecoveryUI::draw_menu_and_text_buffer_locked(
    const std::vector<std::string>& help_message) {
  const int width = ScreenWidth();
  const int height = ScreenHeight();
  const int pad_x = std::max(margin_width_ + kMenuIndent, width / 18);
  const int content_x = pad_x + std::max(12, char_width_);
  int y = margin_height_ + std::max(char_height_, height / 36);

  if (fastbootd_logo_ && fastbootd_logo_enabled_) {
    auto logo_w = gr_get_width(fastbootd_logo_.get());
    auto logo_h = gr_get_height(fastbootd_logo_.get());
    auto centered_x = width / 2 - logo_w / 2;
    DrawSurface(fastbootd_logo_.get(), 0, 0, logo_w, logo_h, centered_x, y);
    y += logo_h + char_height_;
  }

  // Reserve a clean bottom footer strip for navigation hints.
  const int footer_pad_y = std::max(10, char_height_ / 2);
  const int footer_lines = static_cast<int>(help_message.size());
  const int footer_h =
      footer_lines > 0 ? footer_lines * (char_height_ + 4) + footer_pad_y * 2 : 0;
  const int footer_top = height - margin_height_ - footer_h;

  menu_hit_rects_.clear();
  back_hit_rect_ = HitRect{};
  alai_row_h_.store(0, std::memory_order_relaxed);
  alai_vis_count_ = 0;

  if (menu_) {
    // Header zone: title lines centered cleanly.
    for (size_t i = 0; i < title_lines_.size(); i++) {
      const std::string& line = title_lines_[i];
      const int text_w = gr_measure(gr_sys_font(), line.c_str());
      const int tx = std::max(pad_x, (width - text_w) / 2);
      if (i == 0) {
        SetColor(UIElement::INFO);
      } else {
        SetColor(UIElement::LOG);
      }
      y += DrawTextLine(tx, y, line, i == 0);
      if (i == 0) {
        y += std::max(4, char_height_ / 4);
      }
    }

    y += std::max(8, char_height_ / 2);
    y += DrawHorizontalRule(y);
    y += std::max(10, char_height_ / 2);

    // Optional menu header (e.g., wipe confirmation or submenu title).
    y += menu_->DrawHeader(content_x, y);

    // Menu items with roomy pill styling spanning the content width.
    const int items_top_y = y;
    y += menu_->DrawItems(content_x, y, width, IsLongPress());
    if (menu_->IsTextMenu()) {
      const TextMenu* text_menu = static_cast<const TextMenu*>(menu_.get());
      if (!text_menu->scrollable()) {
        int ry = items_top_y + 14 + 4;
        const int rh = char_height_ + 4;
        for (size_t i = text_menu->MenuStart(); i < text_menu->MenuEnd(); ++i) {
          menu_hit_rects_.emplace_back(i, HitRect{ 0, ry - 2, width, ry - 2 + rh });
          ry += rh;
        }
        alai_row_h_.store(rh, std::memory_order_relaxed);
      } else {
        const int row_pad_y = std::max(8, char_height_ / 2);
        const int row_height = char_height_ + row_pad_y * 2;
        const int row_gap = std::max(4, char_height_ / 6);
        int ry = items_top_y + row_gap * 2;
        for (size_t i = text_menu->MenuStart(); i < text_menu->MenuEnd(); ++i) {
          menu_hit_rects_.emplace_back(i, HitRect{ pad_x, ry, width - pad_x, ry + row_height });
          ry += row_height + row_gap;
        }
        alai_row_h_.store(row_height + row_gap, std::memory_order_relaxed);
      }
      if (text_menu->MenuEnd() > text_menu->MenuStart()) {
        alai_vis_count_ = text_menu->MenuEnd() - text_menu->MenuStart();
      }
    }
  }

  // Bottom console zone for recovery log output (above the footer bar).
  const int log_bottom = footer_top - std::max(8, char_height_ / 2);
  const int log_top_limit = y + std::max(8, char_height_ / 2);
  if (log_bottom >= log_top_limit) {
    gr_color(38, 44, 59, 255);
    gr_fill(pad_x, y + 4, width - pad_x, y + 6);

    SetColor(UIElement::LOG);
    int row = text_row_;
    size_t count = 0;
    for (int ty = log_bottom - char_height_; ty >= log_top_limit && count < text_rows_;
         ty -= (char_height_ + 2), ++count) {
      DrawTextLine(pad_x, ty, text_[row], false);
      --row;
      if (row < 0) row = text_rows_ - 1;
    }
  }

  // Elevated bottom footer strip pinned to the bottom of the screen.
  if (footer_h > 0) {
    gr_color(17, 20, 28, 255);
    gr_fill(0, footer_top, width, height);
    gr_color(38, 44, 59, 255);
    gr_fill(0, footer_top, width, footer_top + 2);

    int fy = footer_top + footer_pad_y;
    SetColor(UIElement::INFO);
    for (const auto& line : help_message) {
      const int text_w = gr_measure(gr_sys_font(), line.c_str());
      const int fx = std::max(pad_x, (width - text_w) / 2);
      fy += DrawTextLine(fx, fy, line, false);
    }
  }
}

// Redraw everything on the screen and flip the screen (make it visible).
// Should only be called with updateMutex locked.
void ScreenRecoveryUI::update_screen_locked() {
  draw_screen_locked();
  gr_flip();
}

// Updates only the progress bar, if possible, otherwise redraws the screen.
// Should only be called with updateMutex locked.
void ScreenRecoveryUI::update_progress_locked() {
  if (show_text || !pagesIdentical || (!IsWearable() && HasAlaiFonts())) {
    draw_screen_locked();  // Must redraw the whole screen
    pagesIdentical = true;
  } else {
    draw_foreground_locked();  // Draw only the progress bar and overlays
  }
  gr_flip();
}

void ScreenRecoveryUI::ProgressThreadLoop() {
  double interval = 1.0 / animation_fps_;
  while (!progress_thread_stopped_) {
    double start = now();
    bool redraw = false;
    {
      std::lock_guard<std::mutex> lg(updateMutex);

      // update the installation animation, if active
      // skip this if we have a text overlay (too expensive to update), except on the Alai
      // log-backed progress screen where only the flat bar segment moves.
      const bool alai_log_progress =
          !IsWearable() && HasAlaiFonts() && menu_ == nullptr && text_ != file_viewer_text_;
      if ((current_icon_ == INSTALLING_UPDATE || current_icon_ == ERASING) &&
          (!show_text || alai_log_progress)) {
        if (!IsWearable() && HasAlaiFonts()) {
          if (progressBarType == INDETERMINATE) {
            indeterminate_phase_ += interval * 1.15;
            redraw = true;
          }
        } else {
          if (!intro_done_) {
            if (current_frame_ == intro_frames_.size() - 1) {
              intro_done_ = true;
              current_frame_ = 0;
            } else {
              ++current_frame_;
            }
          } else {
            current_frame_ = (current_frame_ + 1) % loop_frames_.size();
          }
          redraw = true;
        }
      }

      // move the progress bar forward on timed intervals, if configured
      int duration = progressScopeDuration;
      if (progressBarType == DETERMINATE && duration > 0) {
        double elapsed = now() - progressScopeTime;
        float p = 1.0 * elapsed / duration;
        if (p > 1.0) p = 1.0;
        if (p > progress) {
          progress = p;
          redraw = true;
        }
      }

      if (redraw) update_progress_locked();
    }

    double end = now();
    // minimum of 20ms delay between frames
    double delay = interval - (end - start);
    if (delay < 0.02) delay = 0.02;
    usleep(static_cast<useconds_t>(delay * 1000000));
  }
}

std::unique_ptr<GRSurface> ScreenRecoveryUI::LoadBitmap(const std::string& filename) {
  GRSurface* surface;
  if (auto result = res_create_display_surface(filename.c_str(), &surface); result < 0) {
    LOG(ERROR) << "Failed to load bitmap " << filename << " (error " << result << ")";
    return nullptr;
  }
  return std::unique_ptr<GRSurface>(surface);
}

std::unique_ptr<GRSurface> ScreenRecoveryUI::LoadLocalizedBitmap(const std::string& filename) {
  GRSurface* surface;
  auto result = res_create_localized_alpha_surface(filename.c_str(), locale_.c_str(), &surface);
  if (result == 0) {
    return std::unique_ptr<GRSurface>(surface);
  }
  // TODO(xunchang) create a error code enum to refine the retry condition.
  LOG(WARNING) << "Failed to load bitmap " << filename << " for locale " << locale_ << " (error "
               << result << "). Falling back to use default locale.";

  result = res_create_localized_alpha_surface(filename.c_str(), DEFAULT_LOCALE, &surface);
  if (result == 0) {
    return std::unique_ptr<GRSurface>(surface);
  }

  LOG(ERROR) << "Failed to load bitmap " << filename << " for locale " << DEFAULT_LOCALE
             << " (error " << result << ")";
  return nullptr;
}

static char** Alloc2d(size_t rows, size_t cols) {
  char** result = new char*[rows];
  for (size_t i = 0; i < rows; ++i) {
    result[i] = new char[cols];
    memset(result[i], 0, cols);
  }
  return result;
}

// Choose the right background string to display during update.
void ScreenRecoveryUI::SetSystemUpdateText(bool security_update) {
  if (security_update) {
    installing_text_ = LoadLocalizedBitmap("installing_security_text");
  } else {
    installing_text_ = LoadLocalizedBitmap("installing_text");
  }
  Redraw();
}

bool ScreenRecoveryUI::InitTextParams() {
  // gr_init() would return successfully on font initialization failure.
  if (gr_sys_font() == nullptr) {
    return false;
  }
  gr_font_size(gr_sys_font(), &char_width_, &char_height_);
  text_rows_ = (ScreenHeight() - margin_height_ * 2) / char_height_;
  text_cols_ = (ScreenWidth() - margin_width_ * 2) / char_width_;
  return true;
}

bool ScreenRecoveryUI::LoadWipeDataMenuText() {
  // Ignores the errors since the member variables will stay as nullptr.
  cancel_wipe_data_text_ = LoadLocalizedBitmap("cancel_wipe_data_text");
  factory_data_reset_text_ = LoadLocalizedBitmap("factory_data_reset_text");
  try_again_text_ = LoadLocalizedBitmap("try_again_text");
  wipe_data_confirmation_text_ = LoadLocalizedBitmap("wipe_data_confirmation_text");
  wipe_data_menu_header_text_ = LoadLocalizedBitmap("wipe_data_menu_header_text");
  return true;
}

static bool InitGraphics() {
  // Default timeout is 5 seconds, same as init wait for file
  // 10ms increments
  const unsigned timeout =
      android::base::GetIntProperty("ro.recovery.ui.graphics_timeout_ms", 5000) / 10;
  for (auto retry = timeout; retry > 0; --retry) {
    if (gr_init() == 0) {
      if (retry < timeout) {
        // Log message like init wait for file completion log for consistency.
        LOG(WARNING) << "wait for 'graphics' took " << ((timeout - retry) * 10) << "ms";
      }
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  // Log message like init wait for file timeout log for consistency.
  LOG(ERROR) << "timeout wait for 'graphics' took " << (timeout * 10) << "ms";
  return false;
}

bool ScreenRecoveryUI::Init(const std::string& locale) {
  RecoveryUI::Init(locale);

  if (!InitGraphics()) {
    return false;
  }
  is_graphics_available = true;

  if (!InitTextParams()) {
    return false;
  }

  // Are we portrait or landscape?
  layout_ = (gr_fb_width() > gr_fb_height()) ? LANDSCAPE : PORTRAIT;
  // Are we the large variant of our base layout?
  if (gr_fb_height() > PixelsFromDp(800)) ++layout_;

  text_ = Alloc2d(text_rows_, text_cols_ + 1);
  file_viewer_text_ = Alloc2d(text_rows_, text_cols_ + 1);

  text_col_ = text_row_ = 0;

  // Set up the locale info.
  SetLocale(locale);

  error_icon_ = LoadBitmap("icon_error");

  progress_bar_empty_ = LoadBitmap("progress_empty");
  progress_bar_fill_ = LoadBitmap("progress_fill");
  stage_marker_empty_ = LoadBitmap("stage_empty");
  stage_marker_fill_ = LoadBitmap("stage_fill");

  erasing_text_ = LoadLocalizedBitmap("erasing_text");
  no_command_text_ = LoadLocalizedBitmap("no_command_text");
  error_text_ = LoadLocalizedBitmap("error_text");

  if (android::base::GetBoolProperty("ro.boot.dynamic_partitions", false)) {
    fastbootd_logo_ = LoadBitmap("fastbootd");
  }

  // Background text for "installing_update" could be "installing update" or
  // "installing security update". It will be set after Init() according to the commands in BCB.
  installing_text_.reset();

  LoadWipeDataMenuText();

  LoadAnimation();
  LoadAlaiAssets();

  // Keep the progress bar updated, even when the process is otherwise busy.
  progress_thread_ = std::thread(&ScreenRecoveryUI::ProgressThreadLoop, this);

  // set the callback for hall sensor event
  (void)ev_sync_sw_state([this](auto&& a, auto&& b) { return this->SetSwCallback(a, b);});

  return true;
}

std::string ScreenRecoveryUI::GetLocale() const {
  return locale_;
}

void ScreenRecoveryUI::LoadAnimation() {
  std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(Paths::Get().resource_dir().c_str()),
                                                closedir);
  dirent* de;
  std::vector<std::string> intro_frame_names;
  std::vector<std::string> loop_frame_names;

  while ((de = readdir(dir.get())) != nullptr) {
    int value, num_chars;
    if (sscanf(de->d_name, "intro%d%n.png", &value, &num_chars) == 1) {
      intro_frame_names.emplace_back(de->d_name, num_chars);
    } else if (sscanf(de->d_name, "loop%d%n.png", &value, &num_chars) == 1) {
      loop_frame_names.emplace_back(de->d_name, num_chars);
    }
  }

  size_t intro_frames = intro_frame_names.size();
  size_t loop_frames = loop_frame_names.size();

  // It's okay to not have an intro.
  if (intro_frames == 0) intro_done_ = true;
  // But you must have an animation.
  if (loop_frames == 0) abort();

  std::sort(intro_frame_names.begin(), intro_frame_names.end());
  std::sort(loop_frame_names.begin(), loop_frame_names.end());

  intro_frames_.clear();
  intro_frames_.reserve(intro_frames);
  for (const auto& frame_name : intro_frame_names) {
    intro_frames_.emplace_back(LoadBitmap(frame_name));
  }

  loop_frames_.clear();
  loop_frames_.reserve(loop_frames);
  for (const auto& frame_name : loop_frame_names) {
    loop_frames_.emplace_back(LoadBitmap(frame_name));
  }
}

void ScreenRecoveryUI::SetBackground(Icon icon) {
  std::lock_guard<std::mutex> lg(updateMutex);

  current_icon_ = icon;
  update_screen_locked();
}

void ScreenRecoveryUI::SetProgressType(ProgressType type) {
  std::lock_guard<std::mutex> lg(updateMutex);
  if (progressBarType != type) {
    progressBarType = type;
  }
  progressScopeStart = 0;
  progressScopeSize = 0;
  progress = 0;
  update_progress_locked();
}

void ScreenRecoveryUI::ShowProgress(float portion, float seconds) {
  std::lock_guard<std::mutex> lg(updateMutex);
  progressBarType = DETERMINATE;
  progressScopeStart += progressScopeSize;
  progressScopeSize = portion;
  progressScopeTime = now();
  progressScopeDuration = seconds;
  progress = 0;
  update_progress_locked();
}

void ScreenRecoveryUI::SetProgress(float fraction) {
  std::lock_guard<std::mutex> lg(updateMutex);
  if (fraction < 0.0) fraction = 0.0;
  if (fraction > 1.0) fraction = 1.0;
  if (progressBarType == DETERMINATE && fraction > progress) {
    // Skip updates that aren't visibly different on the bar or percentage readout.
    int width = progress_bar_empty_ ? gr_get_width(progress_bar_empty_.get()) : ScreenWidth();
    float scale = std::max(width, 100) * progressScopeSize;
    int old_pct = static_cast<int>(std::lround(progress * progressScopeSize * 100.0f));
    int new_pct = static_cast<int>(std::lround(fraction * progressScopeSize * 100.0f));
    if (static_cast<int>(progress * scale) != static_cast<int>(fraction * scale) ||
        old_pct != new_pct) {
      progress = fraction;
      update_progress_locked();
    }
  }
}

void ScreenRecoveryUI::SetStage(int current, int max) {
  std::lock_guard<std::mutex> lg(updateMutex);
  stage = current;
  max_stage = max;
}

void ScreenRecoveryUI::PrintV(const char* fmt, bool copy_to_stdout, va_list ap) {
  std::string str;
  android::base::StringAppendV(&str, fmt, ap);

  if (copy_to_stdout) {
    fputs(str.c_str(), stdout);
  }

  std::lock_guard<std::mutex> lg(updateMutex);
  if (text_rows_ > 0 && text_cols_ > 0) {
    for (const char* ptr = str.c_str(); *ptr != '\0'; ++ptr) {
      if (*ptr == '\n' || text_col_ >= text_cols_) {
        text_[text_row_][text_col_] = '\0';
        text_col_ = 0;
        text_row_ = (text_row_ + 1) % text_rows_;
      }
      if (*ptr != '\n') text_[text_row_][text_col_++] = *ptr;
    }
    text_[text_row_][text_col_] = '\0';
    update_screen_locked();
  }
}

void ScreenRecoveryUI::Print(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  PrintV(fmt, true, ap);
  va_end(ap);
}

void ScreenRecoveryUI::PrintOnScreenOnly(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  PrintV(fmt, false, ap);
  va_end(ap);
}

void ScreenRecoveryUI::PutChar(char ch) {
  std::lock_guard<std::mutex> lg(updateMutex);
  if (ch != '\n') text_[text_row_][text_col_++] = ch;
  if (ch == '\n' || text_col_ >= text_cols_) {
    text_col_ = 0;
    ++text_row_;
  }
}

void ScreenRecoveryUI::ClearText() {
  std::lock_guard<std::mutex> lg(updateMutex);
  text_col_ = 0;
  text_row_ = 0;
  for (size_t i = 0; i < text_rows_; ++i) {
    memset(text_[i], 0, text_cols_ + 1);
  }
}

void ScreenRecoveryUI::ShowFile(FILE* fp) {
  std::vector<off_t> offsets;
  offsets.push_back(ftello(fp));
  ClearText();

  struct stat sb;
  fstat(fileno(fp), &sb);

  bool show_prompt = false;
  while (true) {
    if (show_prompt) {
      PrintOnScreenOnly("--(%d%% of %d bytes)--",
                        static_cast<int>(100 * (double(ftello(fp)) / double(sb.st_size))),
                        static_cast<int>(sb.st_size));
      Redraw();
      while (show_prompt) {
        show_prompt = false;
        int key = WaitKey();
        if (key == static_cast<int>(KeyError::INTERRUPTED)) return;
        if (key == KEY_POWER || key == KEY_ENTER) {
          return;
        } else if (key == KEY_UP || key == KEY_VOLUMEUP) {
          if (offsets.size() <= 1) {
            show_prompt = true;
          } else {
            offsets.pop_back();
            fseek(fp, offsets.back(), SEEK_SET);
          }
        } else {
          if (feof(fp)) {
            return;
          }
          offsets.push_back(ftello(fp));
        }
      }
      ClearText();
    }

    int ch = getc(fp);
    if (ch == EOF) {
      while (text_row_ < text_rows_ - 1) PutChar('\n');
      show_prompt = true;
    } else {
      PutChar(ch);
      if (text_col_ == 0 && text_row_ >= text_rows_ - 1) {
        show_prompt = true;
      }
    }
  }
}

void ScreenRecoveryUI::ShowFile(const std::string& filename) {
  std::unique_ptr<FILE, decltype(&fclose)> fp(fopen(filename.c_str(), "re"), fclose);
  if (!fp) {
    Print("  Unable to open %s: %s\n", filename.c_str(), strerror(errno));
    return;
  }

  char** old_text = text_;
  size_t old_text_col = text_col_;
  size_t old_text_row = text_row_;

  // Swap in the alternate screen and clear it.
  text_ = file_viewer_text_;
  ClearText();

  ShowFile(fp.get());

  text_ = old_text;
  text_col_ = old_text_col;
  text_row_ = old_text_row;
}

std::unique_ptr<Menu> ScreenRecoveryUI::CreateMenu(
    const GRSurface* graphic_header, const std::vector<const GRSurface*>& graphic_items,
    const std::vector<std::string>& text_headers, const std::vector<std::string>& text_items,
    size_t initial_selection) const {
  // horizontal unusable area: margin width + menu indent
  size_t max_width = ScreenWidth() - margin_width_ - kMenuIndent;
  // vertical unusable area: margin height + title lines + helper message + high light bar.
  // It is safe to reserve more space.
  size_t max_height = ScreenHeight() - margin_height_ - char_height_ * (title_lines_.size() + 3);
  if (GraphicMenu::Validate(max_width, max_height, graphic_header, graphic_items)) {
    return std::make_unique<GraphicMenu>(graphic_header, graphic_items, initial_selection, *this);
  }

  fprintf(stderr, "Failed to initialize graphic menu, falling back to use the text menu.\n");

  return CreateMenu(text_headers, text_items, initial_selection);
}

std::unique_ptr<Menu> ScreenRecoveryUI::CreateMenu(const std::vector<std::string>& text_headers,
                                                   const std::vector<std::string>& text_items,
                                                   size_t initial_selection) const {
  if (text_rows_ > 0 && text_cols_ > 1) {
    return std::make_unique<TextMenu>(scrollable_menu_, text_rows_, text_cols_ - 1, text_headers,
                                      text_items, initial_selection, char_height_, *this);
  }

  fprintf(stderr, "Failed to create text menu, text_rows %zu, text_cols %zu.\n", text_rows_,
          text_cols_);
  return nullptr;
}

int ScreenRecoveryUI::SelectMenu(int sel) {
  std::lock_guard<std::mutex> lg(updateMutex);
  menu_hit_rects_.clear();
  back_hit_rect_ = HitRect{};
  alai_row_h_.store(0, std::memory_order_relaxed);
  alai_vis_count_ = 0;

  if (menu_) {
    int old_sel = menu_->selection();
    sel = menu_->Select(sel);

    if (sel != old_sel) {
      update_screen_locked();
    }
  }
  return sel;
}

int ScreenRecoveryUI::MenuItemHeight() const {
  int alai_h = alai_row_h_.load(std::memory_order_relaxed);
  if (alai_h > 0) {
    return alai_h;
  }
  return char_height_ + 2 * std::max(8, char_height_ / 2);
}

int ScreenRecoveryUI::ScrollMenu(int updown) {
  std::lock_guard<std::mutex> lg(updateMutex);
  int sel = Device::kNoAction;
  if (menu_) {
    sel = alai_vis_count_ > 0 ? menu_->Scroll(updown, alai_vis_count_) : menu_->Scroll(updown);
    update_screen_locked();
  }
  return sel;
}

size_t ScreenRecoveryUI::ShowMenu(std::unique_ptr<Menu>&& menu, bool menu_only,
                                  const std::function<int(int, bool)>& key_handler) {
  // Throw away keys pressed previously, so user doesn't accidentally trigger menu items.
  FlushKeys();

  // If there is a key interrupt in progress, return KeyError::INTERRUPTED without starting the
  // menu.
  if (IsKeyInterrupted()) return static_cast<size_t>(KeyError::INTERRUPTED);

  CHECK(menu != nullptr);

  // Starts and displays the menu
  menu_ = std::move(menu);
  SetDirectTapEnabled(!IsWearable());
  Redraw();

  int selected = menu_->selection();
  int chosen_item = -1;
  bool back_requested = false;
  while (chosen_item < 0 && !back_requested) {
    int key = WaitKey();
    if (key == static_cast<int>(KeyError::INTERRUPTED)) {  // WaitKey() was interrupted.
      SetDirectTapEnabled(false);
      return static_cast<size_t>(KeyError::INTERRUPTED);
    }
    if (key == static_cast<int>(KeyError::TOUCH_TAP)) {
      int tx = 0;
      int ty = 0;
      if (ConsumePendingTap(&tx, &ty)) {
        bool activate = false;
        bool back = false;
        int tapped_sel = -1;
        {
          std::lock_guard<std::mutex> lg(updateMutex);
          tapped_sel = HandleMenuTapLocked(tx, ty, selected, activate, back);
        }
        if (back) {
          back_requested = true;
        } else if (activate && tapped_sel >= 0) {
          selected = SelectMenu(tapped_sel);
          chosen_item = tapped_sel;
        }
      }
      continue;
    }
    if (key == static_cast<int>(KeyError::TIMED_OUT)) {  // WaitKey() timed out.
      if (WasTextEverVisible()) {
        continue;
      } else {
        LOG(INFO) << "Timed out waiting for key input; rebooting.";
        SetDirectTapEnabled(false);
        menu_.reset();
        alai_row_h_.store(0, std::memory_order_relaxed);
        alai_vis_count_ = 0;
        Redraw();
        return static_cast<size_t>(KeyError::TIMED_OUT);
      }
    }

    bool visible = IsTextVisible();
    if (key == KEY_BACK && !screen_meta_.back_label.empty()) {
      back_requested = true;
      continue;
    }
    int action = key_handler(key, visible);
    if (action < 0) {
      switch (action) {
        case Device::kHighlightUp:
          selected = SelectMenu(--selected);
          break;
        case Device::kHighlightDown:
          selected = SelectMenu(++selected);
          break;
        case Device::kScrollUp: {
          int next = ScrollMenu(-1);
          if (next >= 0) selected = next;
          break;
        }
        case Device::kScrollDown: {
          int next = ScrollMenu(1);
          if (next >= 0) selected = next;
          break;
        }
        case Device::kInvokeItem:
          chosen_item = selected;
          break;
        case Device::kNoAction:
          break;
        case Device::kDoSideload:
          chosen_item = Device::kDoSideload;
          break;
      }
    } else if (!menu_only) {
      chosen_item = action;
    }
    if (chosen_item == Device::kDoSideload) {
      break;
    }
  }

  SetDirectTapEnabled(false);
  menu_.reset();
  alai_row_h_.store(0, std::memory_order_relaxed);
  alai_vis_count_ = 0;
  Redraw();

  if (back_requested) {
    return static_cast<size_t>(KeyError::BACK);
  }
  return chosen_item;
}

size_t ScreenRecoveryUI::ShowMenu(const std::vector<std::string>& headers,
                                  const std::vector<std::string>& items, size_t initial_selection,
                                  bool menu_only,
                                  const std::function<int(int, bool)>& key_handler) {
  auto menu = CreateMenu(headers, items, initial_selection);
  if (menu == nullptr) {
    return initial_selection;
  }

  return ShowMenu(std::move(menu), menu_only, key_handler);
}

size_t ScreenRecoveryUI::ShowPromptWipeDataMenu(const std::vector<std::string>& backup_headers,
                                                const std::vector<std::string>& backup_items,
                                                const std::function<int(int, bool)>& key_handler) {
  if (!IsWearable() && HasAlaiFonts()) {
    AlaiScreenMeta saved = screen_meta_;
    AlaiScreenMeta meta;
    meta.eyebrow = "RECOVERY WARNING";
    meta.headline = "Data error";
    meta.subcopy = backup_headers.empty() ? "Android system cannot load." : backup_headers[0];
    meta.status_dot = 3;
    meta.show_mark = false;
    meta.danger_rule = true;
    meta.row_meta = {
      { "01", "DEFAULT", false },
      { "02", "ERASE", true },
    };
    meta.footer_left = "VOL +/-  MOVE     PWR  CONFIRM";
    meta.footer_right = "TRY AGAIN DEFAULT";
    SetAlaiScreenMeta(meta);
    size_t res = ShowMenu(backup_headers, backup_items, 0, true, key_handler);
    SetAlaiScreenMeta(saved);
    return (res == static_cast<size_t>(KeyError::BACK)) ? 0 : res;
  }

  auto wipe_data_menu = CreateMenu(wipe_data_menu_header_text_.get(),
                                   { try_again_text_.get(), factory_data_reset_text_.get() },
                                   backup_headers, backup_items, 0);
  if (wipe_data_menu == nullptr) {
    return 0;
  }

  return ShowMenu(std::move(wipe_data_menu), true, key_handler);
}

size_t ScreenRecoveryUI::ShowPromptWipeDataConfirmationMenu(
    const std::vector<std::string>& backup_headers, const std::vector<std::string>& backup_items,
    const std::function<int(int, bool)>& key_handler) {
  if (!IsWearable() && HasAlaiFonts()) {
    AlaiScreenMeta saved = screen_meta_;
    AlaiScreenMeta meta;
    meta.back_label = "<-  CANCEL";
    meta.eyebrow = "DESTRUCTIVE ACTION";
    meta.headline = "Wipe data?";
    meta.subcopy = "This action cannot be undone.";
    meta.status_dot = 4;
    meta.show_mark = false;
    meta.danger_rule = true;
    meta.note_lines = {
      "Erases all personal files, installed apps,",
      "settings and encryption keys on /data.",
    };
    meta.row_meta = {
      { "01", "DEFAULT", false },
      { "02", "ERASE", true },
    };
    meta.footer_left = "VOL +/-  MOVE     PWR  CONFIRM";
    meta.footer_right = "CANCEL DEFAULT";
    SetAlaiScreenMeta(meta);
    size_t res = ShowMenu(backup_headers, backup_items, 0, true, key_handler);
    SetAlaiScreenMeta(saved);
    return (res == static_cast<size_t>(KeyError::BACK)) ? 0 : res;
  }

  auto confirmation_menu =
      CreateMenu(wipe_data_confirmation_text_.get(),
                 { cancel_wipe_data_text_.get(), factory_data_reset_text_.get() }, backup_headers,
                 backup_items, 0);
  if (confirmation_menu == nullptr) {
    return 0;
  }

  return ShowMenu(std::move(confirmation_menu), true, key_handler);
}

bool ScreenRecoveryUI::IsTextVisible() {
  std::lock_guard<std::mutex> lg(updateMutex);
  int visible = show_text;
  return visible;
}

bool ScreenRecoveryUI::WasTextEverVisible() {
  std::lock_guard<std::mutex> lg(updateMutex);
  int ever_visible = show_text_ever;
  return ever_visible;
}

void ScreenRecoveryUI::ShowText(bool visible) {
  std::lock_guard<std::mutex> lg(updateMutex);
  show_text = visible;
  if (show_text) show_text_ever = true;
  update_screen_locked();
}

void ScreenRecoveryUI::Redraw() {
  std::lock_guard<std::mutex> lg(updateMutex);
  update_screen_locked();
}

void ScreenRecoveryUI::KeyLongPress(int) {
  // Redraw so that if we're in the menu, the highlight
  // will change color to indicate a successful long press.
  Redraw();
}

void ScreenRecoveryUI::SetLocale(const std::string& new_locale) {
  locale_ = new_locale;
  rtl_locale_ = false;

  if (!new_locale.empty()) {
    size_t separator = new_locale.find('-');
    // lang has the language prefix prior to the separator, or full string if none exists.
    std::string lang = new_locale.substr(0, separator);

    // A bit cheesy: keep an explicit list of supported RTL languages.
    if (lang == "ar" ||  // Arabic
        lang == "fa" ||  // Persian (Farsi)
        lang == "he" ||  // Hebrew (new language code)
        lang == "iw" ||  // Hebrew (old language code)
        lang == "ur") {  // Urdu
      rtl_locale_ = true;
    }
  }
}

int ScreenRecoveryUI::SetSwCallback(int code, int value) {
  if (!is_graphics_available) { return -1; }
  if (code > SW_MAX) { return -1; }
  if (code != SW_LID) { return 0; }

  /* detect dual display */
  if (!gr_has_multiple_connectors()) { return -1; }

  /* turn off all screen */
  gr_fb_blank(true, DirectRenderManager::DRM_INNER);
  gr_fb_blank(true, DirectRenderManager::DRM_OUTER);
  gr_color(0, 0, 0, 255);
  gr_clear();

  /* turn on the screen */
  gr_fb_blank(false, value);
  gr_flip();

  /* set the retation */
  std::string rotation_str;
  if (value == DirectRenderManager::DRM_OUTER) {
    rotation_str =
      android::base::GetProperty("ro.minui.second_rotation", "ROTATION_NONE");
  } else {
    rotation_str =
      android::base::GetProperty("ro.minui.default_rotation", "ROTATION_NONE");
  }

  if (rotation_str == "ROTATION_RIGHT") {
    gr_rotate(GRRotation::RIGHT);
  } else if (rotation_str == "ROTATION_DOWN") {
    gr_rotate(GRRotation::DOWN);
  } else if (rotation_str == "ROTATION_LEFT") {
    gr_rotate(GRRotation::LEFT);
  } else {  // "ROTATION_NONE" or unknown string
    gr_rotate(GRRotation::NONE);
  }
  Redraw();

  return 0;
}
