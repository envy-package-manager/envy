#include "tui.h"

#include "platform.h"
#include "termination.h"
#include "util.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iterator>
#include <limits>
#include <mutex>
#include <numeric>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>

#ifndef _WIN32
#include <sys/ioctl.h>
#include <unistd.h>
#endif

using envy::tui::level;

constexpr std::size_t kSeverityLabelWidth{ 3 };
constexpr std::chrono::milliseconds kRefreshIntervalMs{ 33 };  // 30fps

constexpr char const *kAnsiClearToEol{ "\x1b[K" };    // Clear from cursor to end of line
constexpr char const *kAnsiClearToEos{ "\x1b[0J" };   // Clear from cursor to end of screen
constexpr char const *kAnsiEnableWrap{ "\x1b[?7h" };  // Enable auto-wrap mode
constexpr char const *kAnsiDisableWrap{ "\x1b[?7l" };  // Disable auto-wrap mode
constexpr char const *kAnsiShowCursor{ "\x1b[?25h" };  // Show cursor
constexpr char const *kAnsiHideCursor{ "\x1b[?25l" };  // Hide cursor
constexpr char const *kAnsiCursorUpFmt{ "\x1b[%dF" };  // Move cursor up N lines

struct log_event {
  std::chrono::system_clock::time_point timestamp;
  envy::tui::level severity;
  std::string message;
};

struct stdout_event {
  std::string message;
};

struct section_line_event {  // a committed progress row: pre-rendered, no prefix, stderr
  std::string text;
};

using log_entry =
    std::variant<log_event, stdout_event, section_line_event, envy::trace_record>;

struct tui {
  std::queue<log_entry> messages;
  std::function<void(std::string_view)> output_handler;
  std::thread worker;
  std::mutex mutex;  // protects messages queue and cv
  std::condition_variable cv;
  std::atomic_bool stop_requested{ false };
  std::optional<envy::tui::level> level_threshold;
  bool decorated{ false };
  bool initialized{ false };
  bool trace_stderr{ false };
  std::FILE *trace_file{ nullptr };
  std::atomic<int> stdout_error{ 0 };  // errno of the first failed write
} s_tui{};

struct section_state {
  unsigned handle;
  std::string display;  // stamped onto every frame this row publishes
  envy::tui::section_frame cached_frame;
  bool has_content{ false };  // True after first set_content call
  bool complete{ false };     // Suppresses fallback rendering

  std::string last_fallback_output;
  std::chrono::steady_clock::time_point last_fallback_print_time;
  std::uint64_t fallback_writes{ 0 };  // bumped on each last_fallback_output write
};

struct tui_progress_state {
  std::vector<section_state> sections;
  unsigned next_handle{ 1 };
  int last_line_count{ 0 };
  std::size_t max_label_width{ 0 };
  std::size_t max_display_width{ 0 };
  std::mutex interactive_mutex;  // held by whoever owns the terminal, renderer included
  bool enabled{ true };
  std::atomic_bool cursor_hidden{ false };
  std::atomic_bool painting{ false };  // a frame is in flight
  std::atomic_bool paused{ false };    // by a signal handler: start none
} s_progress{};

std::atomic_bool envy::tui::g_trace_enabled{ false };

#ifdef ENVY_UNIT_TEST
namespace envy::tui::test {
int g_terminal_width{ 0 };
int g_terminal_height{ 0 };
bool g_isatty{ true };
std::chrono::steady_clock::time_point g_now{};
}  // namespace envy::tui::test
#endif

namespace {

int get_terminal_width() {
#ifdef ENVY_UNIT_TEST
  if (envy::tui::test::g_terminal_width > 0) { return envy::tui::test::g_terminal_width; }
#endif

#ifdef _WIN32
  CONSOLE_SCREEN_BUFFER_INFO csbi;
  if (GetConsoleScreenBufferInfo(GetStdHandle(STD_ERROR_HANDLE), &csbi)) {
    return csbi.dwSize.X;
  }
  return 80;
#else
  struct winsize ws;
  if (ioctl(STDERR_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) { return ws.ws_col; }
  return 80;
#endif
}

// Rows on screen, 0 when unknown.
int get_terminal_height() {
#ifdef ENVY_UNIT_TEST
  return envy::tui::test::g_terminal_height;
#elif defined(_WIN32)
  CONSOLE_SCREEN_BUFFER_INFO csbi;  // the window: dwSize.Y counts the scrollback too
  return GetConsoleScreenBufferInfo(GetStdHandle(STD_ERROR_HANDLE), &csbi)
             ? csbi.srWindow.Bottom - csbi.srWindow.Top + 1
             : 0;
#else
  struct winsize ws;
  return ioctl(STDERR_FILENO, TIOCGWINSZ, &ws) == 0 ? ws.ws_row : 0;
#endif
}

bool is_ansi_supported() {
#ifdef ENVY_UNIT_TEST
  return envy::tui::test::g_isatty;
#endif

  if (!envy::platform::is_tty()) { return false; }

#ifdef _WIN32
  HANDLE const h{ GetStdHandle(STD_ERROR_HANDLE) };
  DWORD mode{ 0 };
  if (GetConsoleMode(h, &mode)) {
    mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    if (SetConsoleMode(h, mode)) { return true; }
  }
  return false;
#else
  char const *const term{ std::getenv("TERM") };
  return term && std::strcmp(term, "dumb") != 0;
#endif
}

std::chrono::steady_clock::time_point get_now() {
#ifdef ENVY_UNIT_TEST
  if (envy::tui::test::g_now.time_since_epoch().count() > 0) {
    return envy::tui::test::g_now;
  }
#endif
  return std::chrono::steady_clock::now();
}

// Calculate visible character count, ignoring ANSI escape sequences.
// Handles SGR (Select Graphic Rendition) sequences: ESC [ ... m
// Returns the number of printable characters that will appear on screen.
int calculate_visible_length(std::string_view str) {
  int visible_count{ 0 };
  bool in_escape{ false };

  for (std::size_t i = 0; i < str.size(); ++i) {
    char const c{ str[i] };

    if (c == '\x1b' && i + 1 < str.size() && str[i + 1] == '[') {
      // Start of ANSI escape sequence
      in_escape = true;
      ++i;  // Skip the '['
    } else if (in_escape) {
      // Inside escape sequence - look for terminator
      if (c == 'm') { in_escape = false; }
      // Otherwise stay in escape mode (consuming sequence chars)
    } else if (c == '\t') {
      // Tabs render as 8 columns (simplified - proper tab stops would be more complex)
      visible_count += 8;
    } else {
      // Regular printable character
      ++visible_count;
    }
  }

  return visible_count;
}

// Truncate a string to exactly `target_width` visible characters, preserving ANSI codes.
// Truncates at the last visible character that fits within target_width.
// Returns the truncated string with all ANSI escape sequences preserved.
std::string truncate_to_width_ansi_aware(std::string const &str, int target_width) {
  if (target_width <= 0) { return ""; }

  int visible_count{ 0 };
  bool in_escape{ false };
  std::size_t last_valid_pos{ 0 };

  for (std::size_t i = 0; i < str.size(); ++i) {
    char const c{ str[i] };

    if (c == '\x1b' && i + 1 < str.size() && str[i + 1] == '[') {
      in_escape = true;
      ++i;  // Skip the '['
    } else if (in_escape) {
      if (c == 'm') {
        in_escape = false;
        last_valid_pos = i + 1;  // Include the 'm'
      }
    } else if (c == '\t') {
      // Tabs render as 8 columns
      visible_count += 8;
      if (visible_count <= target_width) {
        last_valid_pos = i + 1;
      } else {
        // Exceeded width, truncate here
        break;
      }
    } else {
      // Regular visible character
      ++visible_count;
      if (visible_count <= target_width) {
        last_valid_pos = i + 1;
      } else {
        // Exceeded width, truncate here
        break;
      }
    }
  }

  return str.substr(0, last_valid_pos);
}

// Pad a string to exactly `target_width` visible characters by appending spaces.
// Preserves ANSI escape sequences while calculating visible length.
// If visible length already >= target_width, truncates to target_width.
std::string pad_to_width(std::string const &str, int target_width) {
  int const visible{ calculate_visible_length(str) };

  if (visible > target_width) {
    // Too long - truncate first, then pad
    std::string truncated{ truncate_to_width_ansi_aware(str, target_width) };
    int const truncated_visible{ calculate_visible_length(truncated) };
    if (truncated_visible < target_width) {
      // Truncation may result in fewer chars than target (e.g., tab boundaries)
      int const padding{ target_width - truncated_visible };
      return truncated + std::string(padding, ' ');
    }
    return truncated;
  } else if (visible == target_width) {
    // Exact fit
    return str;
  }

  // Too short - pad
  int const padding{ target_width - visible };
  return str + std::string(padding, ' ');
}

constexpr char const *kSpinnerFrames[]{ "|", "/", "-", "\\" };

// Two padded columns ahead of what a row is saying: the label, then the spec's DISPLAY.
// Both are the widest any row has published, so the bars line up down the screen; a
// display column of zero means no spec set one and the column is not there at all.
struct row_widths {
  std::size_t label{ 0 };
  std::size_t display{ 0 };
};

// Columns a display occupies, near enough: a UTF-8 continuation byte advances none, so
// "café" measures 4 where size() says 5. Wide and combining characters count one --
// a DISPLAY is a short label its spec author chose, not arbitrary text.
std::size_t display_columns(std::string_view text) {
  return static_cast<std::size_t>(
      std::ranges::count_if(text, [](char c) { return (c & 0xC0) != 0x80; }));
}

std::string row_prefix(std::string_view label,
                       std::string_view display,
                       row_widths widths) {
  std::string out{ label };
  if (out.size() < widths.label) { out.append(widths.label - out.size(), ' '); }
  if (widths.display) {
    out += ' ';
    out += display;
    if (auto const drawn{ display_columns(display) }; drawn < widths.display) {
      out.append(widths.display - drawn, ' ');
    }
  }
  return out;
}

std::string render_progress_bar(envy::tui::progress_data const &data,
                                std::string_view label,
                                std::string_view display,
                                row_widths widths,
                                int width) {
  constexpr int kBarChars{ 20 };
  int const filled{ static_cast<int>((data.percent / 100.0) * kBarChars) };

  std::ostringstream oss;
  oss << row_prefix(label, display, widths);

  // Right-justified percentage (3 chars: "  5%", " 42%", "100%")
  oss << " " << std::setw(3) << static_cast<int>(data.percent) << "%";

  // Progress bar
  oss << " [";
  for (int i{ 0 }; i < kBarChars; ++i) {
    if (i < filled) {
      oss << "=";
    } else if (i == filled) {
      oss << ">";
    } else {
      oss << " ";
    }
  }
  oss << "]";

  // Status text (downloaded amount) on the right
  if (!data.status.empty()) {
    // Truncate status if it would wrap the terminal width
    std::string const prefix{ oss.str() };
    int const base_len{ static_cast<int>(prefix.size()) +
                        1 };  // pending space before status
    int const available{ width > 0 ? width - base_len : std::numeric_limits<int>::max() };
    std::string status{ data.status };
    if (available > 0 && static_cast<int>(status.size()) > available) {
      if (available > 3) {
        status.resize(static_cast<std::size_t>(available - 3));
        status += "...";
      } else {
        status.resize(static_cast<std::size_t>(available));
      }
    }

    oss << " " << status;
  }

  oss << "\n";
  return oss.str();
}

std::string render_text_stream(envy::tui::text_stream_data const &data,
                               std::string_view label,
                               std::string_view display,
                               row_widths widths,
                               int width,
                               std::chrono::steady_clock::time_point now) {
  // Determine which lines to render
  std::size_t const num_lines{ data.lines.size() };
  std::size_t const start_idx{ data.line_limit > 0 && num_lines > data.line_limit
                                   ? num_lines - data.line_limit
                                   : 0 };

  // Compute spinner frame
  auto const elapsed{ now - data.start_time };
  auto const elapsed_ms{
    std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
  };
  std::size_t const frame_index{ static_cast<std::size_t>((elapsed_ms / 100) % 4) };

  std::ostringstream oss;
  oss << row_prefix(label, display, widths);
  oss << " " << kSpinnerFrames[frame_index] << " "
      << (data.header_text.empty() ? "build output:" : data.header_text) << "\n";

  for (std::size_t i = start_idx; i < data.lines.size(); ++i) {
    oss << "   " << data.lines[i] << "\n";
  }

  return oss.str();
}

std::string render_spinner(envy::tui::spinner_data const &data,
                           std::string_view label,
                           std::string_view display,
                           row_widths widths,
                           int width,
                           std::chrono::steady_clock::time_point now) {
  auto const elapsed{ now - data.start_time };
  auto const elapsed_ms{
    std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
  };
  std::size_t const frame_index{ static_cast<std::size_t>(
      (elapsed_ms / data.frame_duration.count()) % 4) };

  std::ostringstream oss;
  oss << row_prefix(label, display, widths);
  oss << " " << kSpinnerFrames[frame_index] << " " << data.text << "\n";

  return oss.str();
}

std::string render_static_text(envy::tui::static_text_data const &data,
                               std::string_view label,
                               std::string_view display,
                               row_widths widths,
                               int width) {
  std::ostringstream oss;
  oss << row_prefix(label, display, widths);
  oss << " " << data.text << "\n";

  return oss.str();
}

// A child row one level deeper: its label and every descendant's, so a git fetch's
// submodule rows sit under it even when that fetch is itself a child row.
envy::tui::section_frame indented(envy::tui::section_frame frame) {
  frame.label = "  " + frame.label;
  for (auto &child : frame.children) { child = indented(std::move(child)); }
  return frame;
}

std::string render_section_frame_fallback(envy::tui::section_frame const &frame,
                                          std::chrono::steady_clock::time_point now) {
  if (!frame.children.empty()) {
    std::string output;
    auto parent_copy{ frame };
    parent_copy.children.clear();
    if (!parent_copy.phase_label.empty()) {
      parent_copy.label += " (" + parent_copy.phase_label + ")";
      parent_copy.phase_label.clear();
    }
    output += render_section_frame_fallback(parent_copy, now);

    for (auto const &child : frame.children) {
      output += render_section_frame_fallback(indented(child), now);
    }
    return output;
  }

  // The label already carries its own brackets, and an indented child carries none.
  std::string const prefix{ frame.label + " " +
                            (frame.display.empty() ? "" : frame.display + " ") };

  // Elapsed-time dot cycle, 1-4 dots, shared by the two animated rows.
  auto const dots{ [&](std::chrono::steady_clock::time_point start) {
    auto const secs{
      std::chrono::duration_cast<std::chrono::seconds>(now - start).count()
    };
    return std::string(static_cast<std::size_t>((secs % 4) + 1), '.');
  } };

  // One overload per alternative, so a new content type is a compile error here rather
  // than the silently-empty row an if-constexpr cascade's trailing return would give.
  return envy::visit(
      envy::match{ [&](envy::tui::progress_data const &data) {
                    std::ostringstream oss;
                    oss << prefix << data.status << ": " << std::fixed
                        << std::setprecision(1) << data.percent << "%\n";
                    return oss.str();
                  },
                   [&](envy::tui::text_stream_data const &data) {
                     std::size_t const start_idx{ (data.line_limit > 0 &&
                                                   data.lines.size() > data.line_limit)
                                                      ? data.lines.size() - data.line_limit
                                                      : 0 };
                     std::ostringstream oss;
                     oss << prefix << dots(data.start_time) << " "
                         << (data.header_text.empty() ? "build output:" : data.header_text)
                         << "\n";
                     for (std::size_t i{ start_idx }; i < data.lines.size(); ++i) {
                       oss << "   " << data.lines[i] << "\n";
                     }
                     return oss.str();
                   },
                   [&](envy::tui::spinner_data const &data) {
                     std::ostringstream oss;
                     oss << prefix << data.text << dots(data.start_time) << "\n";
                     return oss.str();
                   },
                   [&](envy::tui::static_text_data const &data) {
                     std::ostringstream oss;
                     oss << prefix << data.text << "\n";
                     return oss.str();
                   } },
      frame.content);
}

std::string render_section_frame(envy::tui::section_frame const &frame,
                                 row_widths widths,
                                 int width,
                                 bool ansi_mode,
                                 std::chrono::steady_clock::time_point now) {
  if (!ansi_mode) { return render_section_frame_fallback(frame, now); }

  if (!frame.children.empty()) {
    // Parent line (with optional phase suffix), then children indented by two spaces
    std::string output;
    auto parent_copy{ frame };
    parent_copy.children.clear();
    if (!parent_copy.phase_label.empty()) {
      parent_copy.label += " (" + parent_copy.phase_label + ")";
      parent_copy.phase_label.clear();
    }
    output += render_section_frame(parent_copy, widths, width, ansi_mode, now);

    for (auto const &child : frame.children) {
      auto deeper{ indented(child) };
      envy::tui::section_frame const child_copy{ .label = std::move(deeper.label),
                                                 .content = std::move(deeper.content),
                                                 .children = std::move(deeper.children),
                                                 .phase_label = child.phase_label };
      output += render_section_frame(child_copy, widths, width, ansi_mode, now);
    }
    return output;
  }

  return envy::visit(
      envy::match{
          [&](envy::tui::progress_data const &data) {
            return render_progress_bar(data, frame.label, frame.display, widths, width);
          },
          [&](envy::tui::text_stream_data const &data) {
            return render_text_stream(data,
                                      frame.label,
                                      frame.display,
                                      widths,
                                      width,
                                      now);
          },
          [&](envy::tui::spinner_data const &data) {
            return render_spinner(data, frame.label, frame.display, widths, width, now);
          },
          [&](envy::tui::static_text_data const &data) {
            return render_static_text(data, frame.label, frame.display, widths, width);
          } },
      frame.content);
}

int count_wrapped_lines(std::string const &text, int width_hint) {
  int const effective_width{ width_hint > 0 ? width_hint : 80 };
  int lines{ 0 };
  int col{ 0 };
  for (char c : text) {
    if (c == '\n') {
      ++lines;
      col = 0;
      continue;
    }
    ++col;
    if (col > effective_width) {
      ++lines;
      col = 1;  // Current char is first char of new line
    }
  }
  if (col > 0) { ++lines; }
  return lines;
}

std::string truncate_lines_to_width(std::string const &text, int width_hint) {
  if (width_hint <= 0) { return text; }

  std::string out;
  out.reserve(text.size());

  int col{ 0 };
  for (char c : text) {
    if (c == '\n') {
      out.push_back(c);
      col = 0;
      continue;
    }
    if (col < width_hint) {
      out.push_back(c);
      ++col;
    }
  }

  return out;
}

// A frame's lines, each clamped to `width`: what the terminal can actually show.
std::vector<std::string> frame_lines_to_width(std::string const &frame, int width) {
  std::vector<std::string> lines;
  std::istringstream iss{ frame };
  std::string line;
  while (std::getline(iss, line)) {
    lines.push_back(truncate_to_width_ansi_aware(line, width));
  }
  return lines;
}

std::string truncate_frame_to_width(std::string const &frame, int width) {
  std::string out;
  for (auto const &line : frame_lines_to_width(frame, width)) {
    out += line;
    out += '\n';
  }
  return out;
}

void emit(std::string_view bytes) {
  if (bytes.empty()) { return; }
  if (s_tui.output_handler) {
    s_tui.output_handler(bytes);
  } else {
    std::fwrite(bytes.data(), 1, bytes.size(), stderr);
  }
}

void emit(char const *fmt, int value) {  // the cursor-up escape, the only formatted one
  char buffer[32]{};
  int const written{ std::snprintf(buffer, sizeof(buffer), fmt, value) };
  emit(std::string_view{
      buffer,
      std::min(static_cast<std::size_t>(std::max(0, written)), sizeof(buffer) - 1) });
}

void emit_flush() {
  if (!s_tui.output_handler) { std::fflush(stderr); }
}

// The cursor goes away when the live region first paints and comes back when the worker
// stops -- so it never blinks between two rows, and a run that draws none never moves it.
void hide_cursor_once() {
  if (!s_progress.cursor_hidden.exchange(true)) { emit(kAnsiHideCursor); }
}

void show_cursor_if_hidden() {
  if (s_progress.cursor_hidden.exchange(false)) {
    emit(kAnsiEnableWrap);
    emit(kAnsiShowCursor);
    emit_flush();
  }
}

// Take the live region down for whoever is about to own the terminal.
void pause_rendering() {
  std::lock_guard lock{ s_tui.mutex };
  if (!is_ansi_supported()) { return; }

  if (s_progress.last_line_count) {
    emit("\r");
    if (s_progress.last_line_count > 1) {
      emit(kAnsiCursorUpFmt, s_progress.last_line_count - 1);
    }
    emit(kAnsiClearToEos);
    s_progress.last_line_count = 0;
  }
  show_cursor_if_hidden();  // whoever takes the terminal takes a visible cursor with it
  emit_flush();
}

// The live region, no taller than `max_lines` (0: any height). The cursor cannot climb
// past the top of the screen, so repainting a taller one scrolls copies of it away.
int render_progress_sections_ansi(std::vector<section_state> const &sections,
                                  row_widths widths,
                                  int last_line_count,
                                  int width,
                                  int max_lines,
                                  std::chrono::steady_clock::time_point now) {
  std::vector<std::vector<std::string>> frames;
  std::size_t total{ 0 };
  for (auto const &sec : sections) {
    frames.push_back(
        sec.has_content
            ? frame_lines_to_width(
                  render_section_frame(sec.cached_frame, widths, width, true, now),
                  width)
            : std::vector<std::string>{});
    total += frames.back().size();
  }

  std::size_t room{ total };
  if (max_lines > 0 && total > static_cast<std::size_t>(max_lines)) {
    room = static_cast<std::size_t>(max_lines) - 1;  // the last line counts the rest
    std::size_t left{ room };
    for (bool const complete : { false, true }) {  // rows still working go first
      for (std::size_t i{ 0 }; i < frames.size(); ++i) {
        if (sections[i].complete != complete) { continue; }
        frames[i].resize(std::min(frames[i].size(), left));
        left -= frames[i].size();
      }
    }
  }

  std::vector<std::string> rendered_lines;
  for (auto &frame : frames) {
    std::ranges::move(frame, std::back_inserter(rendered_lines));
  }
  if (room < total) {
    rendered_lines.push_back("... " + std::to_string(total - room) + " more");
  }

  if (rendered_lines.empty() && last_line_count == 0) { return 0; }

  hide_cursor_once();
  emit(kAnsiDisableWrap);

  // Ensure column 0, then move up to start position
  emit("\r");
  if (last_line_count > 1) { emit(kAnsiCursorUpFmt, last_line_count - 1); }

  // Render each line with per-line clear
  int cur_frame_line_count{ 0 };
  for (auto const &line : rendered_lines) {
    if (cur_frame_line_count > 0) {
      emit("\n");
    }  // a \n before all lines except the first
    emit(line);
    emit(kAnsiClearToEol);
    ++cur_frame_line_count;
  }

  // Clear what a taller region left below, from where the cursor already parks: a newline
  // first would make a blank line part of the region, and shutdown would leave it behind.
  if (cur_frame_line_count < last_line_count) { emit(kAnsiClearToEos); }

  emit(kAnsiEnableWrap);
  emit_flush();

  return cur_frame_line_count;
}

void render_fallback_frame_unlocked(std::vector<section_state> const &sections,
                                    std::chrono::steady_clock::time_point now) {
  // Throttle: print only if changed and >= 2s elapsed
  static auto const kFallbackThrottle = [] {
    if (auto const *val = std::getenv("ENVY_TEST_FALLBACK_THROTTLE_MS")) {
      return std::chrono::milliseconds{ std::atoi(val) };
    }
    return std::chrono::milliseconds{ 2000 };
  }();

  struct candidate {
    unsigned handle;
    std::uint64_t fallback_writes;
    std::string output;
  };
  std::vector<candidate> candidates;

  for (auto const &sec : sections) {
    if (!sec.has_content || sec.complete) { continue; }

    std::string output{ render_section_frame_fallback(sec.cached_frame, now) };

    auto const elapsed{ now - sec.last_fallback_print_time };
    bool const due{ sec.cached_frame.terminal || elapsed >= kFallbackThrottle };
    if (output != sec.last_fallback_output && due) {
      candidates.push_back(candidate{ .handle = sec.handle,
                                      .fallback_writes = sec.fallback_writes,
                                      .output = std::move(output) });
    }
  }

  // Claim each row under the lock, then print: a section_commit landing between the print
  // and a later write-back would see a stale last_fallback_output and queue a line that is
  // already on the wire. A committed row is gone by then, so its print is dropped.
  std::vector<std::string> to_print;
  if (!candidates.empty()) {
    std::lock_guard lock{ s_tui.mutex };
    for (auto &cand : candidates) {
      auto const it{ std::ranges::find_if(s_progress.sections, [&cand](auto const &sec) {
        return sec.handle == cand.handle;
      }) };
      if (it == s_progress.sections.end() || it->complete ||
          it->fallback_writes != cand.fallback_writes) {  // gone, done, or said newer
        continue;
      }
      it->last_fallback_output = cand.output;
      it->last_fallback_print_time = now;
      ++it->fallback_writes;
      to_print.push_back(std::move(cand.output));
    }
  }

  for (auto const &output : to_print) { emit(output); }
  emit_flush();
}

}  // namespace

namespace {

std::string_view level_to_string(level value) {
  switch (value) {
    case level::TUI_DEBUG: return "DBG";
    case level::TUI_INFO: return "INF";
    case level::TUI_WARN: return "WRN";
    case level::TUI_ERROR: return "ERR";
  }
  return "UNKNOWN";
}

std::tm make_local_tm(std::time_t time) {
  std::tm result{};

#if defined(_WIN32)
  localtime_s(&result, &time);
#else
  localtime_r(&time, &result);
#endif

  return result;
}

// Decorated prefix "[ts] [LBL] " for the given 3-char label (a log level or the
// literal "TRC" for trace-to-stderr). Empty when decoration is off.
std::string format_prefix(std::string_view label) {
  if (!s_tui.decorated) { return {}; }

  auto const now{ std::chrono::system_clock::now() };
  auto const seconds{ std::chrono::time_point_cast<std::chrono::seconds>(now) };
  auto const millis{
    std::chrono::duration_cast<std::chrono::milliseconds>(now - seconds).count()
  };

  std::time_t const timestamp{ std::chrono::system_clock::to_time_t(now) };
  std::tm const local_tm{ make_local_tm(timestamp) };

  char timestamp_buf[32]{};
  if (std::strftime(timestamp_buf,
                    sizeof(timestamp_buf),
                    "%Y-%m-%d %H:%M:%S",
                    &local_tm) == 0) {
    return {};
  }

  std::ostringstream oss;
  oss << '[' << timestamp_buf << '.' << std::setfill('0') << std::setw(3) << millis
      << "] [" << std::left << std::setfill(' ') << std::setw(kSeverityLabelWidth) << label
      << "] ";
  return oss.str();
}

void flush_messages(std::queue<log_entry> &pending) {
  while (!pending.empty()) {
    auto entry{ std::move(pending.front()) };
    pending.pop();

    if (auto *log_ptr{ std::get_if<log_event>(&entry) }) {
      std::string output;
      if (s_tui.decorated) {
        auto const prefix{ format_prefix(level_to_string(log_ptr->severity)) };
        output.reserve(prefix.size() + log_ptr->message.size() + 1);
        output.append(prefix);
      } else {
        // Undecorated (default): mark warnings/errors compiler-style so they are
        // visible and greppable amid unmarked INFO lines. INFO/DEBUG unprefixed.
        char const *tag{ log_ptr->severity == level::TUI_WARN    ? "warning: "
                         : log_ptr->severity == level::TUI_ERROR ? "error: "
                                                                 : "" };
        output.reserve(std::strlen(tag) + log_ptr->message.size() + 1);
        output.append(tag);
      }
      output.append(log_ptr->message);
      output.push_back('\n');
      emit(output);
    } else if (auto *row_ptr{ std::get_if<section_line_event>(&entry) }) {
      emit(row_ptr->text);
    } else if (auto *stdout_ptr{ std::get_if<stdout_event>(&entry) }) {
      if (auto const &text{ stdout_ptr->message };
          std::fwrite(text.data(), 1, text.size(), stdout) != text.size() ||
          std::fflush(stdout) != 0) {
        int none{ 0 };
        s_tui.stdout_error.compare_exchange_strong(none, errno);
      }
    } else if (auto *trace_ptr{ std::get_if<envy::trace_record>(&entry) }) {
      if (s_tui.trace_stderr) {
        std::string output;
        if (s_tui.decorated) {
          auto const prefix{ format_prefix("TRC") };
          auto const trace_str{ envy::trace_record_to_string(*trace_ptr) };
          output.reserve(prefix.size() + trace_str.size() + 1);
          output.append(prefix);
          output.append(trace_str);
        } else {
          output = envy::trace_record_to_string(*trace_ptr);
        }
        output.push_back('\n');
        emit(output);
      }

      if (s_tui.trace_file) {
        auto const json{ envy::trace_record_to_json(*trace_ptr) + "\n" };
        if (std::fwrite(json.data(), 1, json.size(), s_tui.trace_file) != json.size() ||
            std::fflush(s_tui.trace_file) != 0) {
          // Raw, like the render-exception notice: a diagnostic on the way to abort() does
          // not route itself through the machinery that just failed.
          std::fflush(stderr);
          std::fprintf(stderr, "Fatal: failed to write trace file\n");
          std::fflush(stderr);
          std::abort();
        }
      }
    }
  }

  emit_flush();
}

// Single render cycle: clear section area if needed, flush messages, render sections.
// Returns the number of section lines rendered. `final_paint` shows every row: nothing
// repaints it, and on a TTY the rows are the only record of each package's outcome.
int render_cycle(std::queue<log_entry> &pending,
                 std::vector<section_state> const &sections,
                 row_widths widths,
                 int last_line_count,
                 bool final_paint) {
  int rendered_line_count{ 0 };
  bool const ansi{ is_ansi_supported() };
  auto const now{ get_now() };
  bool const has_messages{ !pending.empty() };

  if (ansi && has_messages && last_line_count > 0) {
    emit("\r");
    if (last_line_count > 1) { emit(kAnsiCursorUpFmt, last_line_count - 1); }
    emit(kAnsiClearToEos);
    emit_flush();
  }

  flush_messages(pending);

  if (s_progress.enabled) {
    int const width{ get_terminal_width() };

    if (ansi) {
      int const effective_last{ has_messages ? 0 : last_line_count };
      rendered_line_count =
          render_progress_sections_ansi(sections,
                                        widths,
                                        effective_last,
                                        width,
                                        final_paint ? 0 : get_terminal_height(),
                                        now);
    } else {
      render_fallback_frame_unlocked(sections, now);
    }
  }

  return rendered_line_count;
}

struct scoped_flag : envy::unmovable {
  explicit scoped_flag(std::atomic_bool &f) : flag{ f } { flag = true; }
  ~scoped_flag() { flag = false; }
  std::atomic_bool &flag;
};

int render_once(bool final_paint = false) {
  std::lock_guard const terminal{ s_progress.interactive_mutex };
  scoped_flag const painting{ s_progress.painting };  // first: a handler waits for it
  if (s_progress.paused) { return 0; }

  std::queue<log_entry> pending;
  std::vector<section_state> sections_snapshot;
  row_widths widths;
  int last_line_count{ 0 };
  {
    std::lock_guard const state{ s_tui.mutex };
    pending.swap(s_tui.messages);
    if (s_progress.enabled) {
      sections_snapshot = s_progress.sections;
      widths = { s_progress.max_label_width, s_progress.max_display_width };
      last_line_count = s_progress.last_line_count;
    }
  }

  int const rendered{
    render_cycle(pending, sections_snapshot, widths, last_line_count, final_paint)
  };

  if (is_ansi_supported()) {
    std::lock_guard const state{ s_tui.mutex };
    if (s_progress.enabled) { s_progress.last_line_count = rendered; }
  }
  return rendered;
}

void worker_thread() {
  envy::termination_block_signals();  // a handler on top of a frame would wait on itself
  auto const tick{ [](bool final_paint) {
    try {
      return render_once(final_paint);
    } catch (std::exception const &e) {
      std::fprintf(stderr, "[TUI render exception: %s]\n", e.what());
    } catch (...) { std::fprintf(stderr, "[TUI render exception: unknown]\n"); }
    std::fflush(stderr);
    return 0;
  } };

  while (!s_tui.stop_requested) {
    tick(false);
    std::unique_lock<std::mutex> lock{ s_tui.mutex };
    s_tui.cv.wait_until(lock, std::chrono::steady_clock::now() + kRefreshIntervalMs, [] {
      return s_tui.stop_requested.load();
    });
  }

  // The last frame closes the live region with the newline it has been withholding.
  if (tick(true) > 0) {
    emit("\n");
    emit_flush();
  }
}

thread_local std::string s_log_ctx;

void log_formatted(level severity, char const *fmt, va_list args) {
  if (!s_tui.initialized || fmt == nullptr) { return; }
  if (s_tui.level_threshold && severity < *s_tui.level_threshold) { return; }

  std::string buffer(1024, '\0');

  va_list args_copy;
  va_copy(args_copy, args);
  int written{ std::vsnprintf(buffer.data(), buffer.size(), fmt, args) };
  if (written <= 0) {
    va_end(args_copy);
    return;
  }

  if (static_cast<std::size_t>(written) >= buffer.size()) {
    buffer.resize(static_cast<std::size_t>(written) + 1);
    written = std::vsnprintf(buffer.data(), buffer.size(), fmt, args_copy);
  }
  va_end(args_copy);

  if (written <= 0) { return; }

  buffer.resize(static_cast<std::size_t>(written));
  if (buffer.empty()) { return; }

  // Ambient package context: "[identity] message". Applied here (on the caller's
  // thread) so the correct thread_local is read before the event is queued.
  if (!s_log_ctx.empty()) { buffer.insert(0, "[" + s_log_ctx + "] "); }

  log_event ev{ .timestamp = std::chrono::system_clock::now(),
                .severity = severity,
                .message = std::move(buffer) };

  {
    std::lock_guard<std::mutex> lock{ s_tui.mutex };
    s_tui.messages.push(log_entry{ std::move(ev) });
  }

  s_tui.cv.notify_one();
}

}  // namespace

namespace envy::tui {

void init() {
  if (s_tui.initialized) {
    throw std::logic_error{ "envy::tui::init called more than once" };
  }

  s_tui.level_threshold = std::nullopt;
  s_tui.decorated = false;
  s_tui.initialized = true;
  g_trace_enabled = false;
}

void configure_trace_outputs(std::vector<trace_output_spec> outputs) {
  if (!s_tui.initialized) {
    throw std::logic_error{ "envy::tui::configure_trace_outputs called before init" };
  }

  if (s_tui.worker.joinable()) {
    throw std::logic_error{ "envy::tui::configure_trace_outputs called while running" };
  }

  // Close previous file if any
  if (s_tui.trace_file) {
    std::fclose(s_tui.trace_file);
    s_tui.trace_file = nullptr;
  }

  s_tui.trace_stderr = false;

  for (auto const &spec : outputs) {
    if (spec.type == trace_output_type::std_err) {
      s_tui.trace_stderr = true;
    } else if (spec.type == trace_output_type::file && spec.file_path) {
      if (s_tui.trace_file) {
        throw std::logic_error{ "Only one trace file output supported" };
      }
      // util_open_file uses _wfopen on Windows so non-ASCII trace paths work.
      s_tui.trace_file = util_open_file(*spec.file_path, "w").release();
      if (!s_tui.trace_file) {
        throw_runtime_error({ "Failed to open trace file: ", spec.file_path->string() });
      }
    }
  }

  g_trace_enabled = s_tui.trace_stderr || s_tui.trace_file;

  // Header record: first line of every trace stream carries the schema version.
  ENVY_TRACE(trace_start, "", .schema = kTraceSchemaVersion);
}

void trace_file_handoff() {
  std::lock_guard const terminal{ s_progress.interactive_mutex };
  if (s_tui.trace_file) {
    std::fclose(s_tui.trace_file);
    s_tui.trace_file = nullptr;
  }
  g_trace_enabled = s_tui.trace_stderr;
}

void run(std::optional<level> threshold, bool decorated_logging) {
  if (!s_tui.initialized) {
    throw std::logic_error{ "envy::tui::run called before init" };
  }

  if (s_tui.worker.joinable()) {
    throw std::logic_error{ "envy::tui::run called while already running" };
  }

  s_tui.level_threshold = std::move(threshold);
  s_tui.decorated = decorated_logging;
  s_tui.stop_requested = false;
  s_tui.worker = std::thread{ worker_thread };
}

void shutdown() {
  if (!s_tui.worker.joinable()) {
    throw std::logic_error{ "envy::tui::shutdown called while not running" };
  }

  s_tui.stop_requested = true;
  s_tui.cv.notify_all();
  s_tui.worker.join();
  s_tui.worker = std::thread{};

  show_cursor_if_hidden();
  s_tui.stop_requested = false;
  g_trace_enabled = false;
  if (s_tui.trace_file) {
    std::fclose(s_tui.trace_file);
    s_tui.trace_file = nullptr;
  }
}

bool is_tty() { return platform::is_tty(); }

int stdout_error() { return s_tui.stdout_error; }

void trace(std::string spec, trace_event_t event) {
  if (!g_trace_enabled) { return; }

  static std::atomic<std::uint32_t> s_next_tid{ 0 };
  thread_local std::uint32_t const tid{ s_next_tid.fetch_add(1) };

  trace_record rec{ .seq = 0,
                    .ts = {},
                    .tid = tid,
                    .spec = std::move(spec),
                    .event = std::move(event) };
  {
    std::lock_guard<std::mutex> lock{ s_tui.mutex };
    // seq and ts under the queue mutex: file order == seq order == ts order.
    static std::uint64_t s_next_seq{ 0 };
    rec.seq = s_next_seq++;
    rec.ts = std::chrono::system_clock::now();
    s_tui.messages.push(log_entry{ std::move(rec) });
  }
  s_tui.cv.notify_one();
}

void debug(char const *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  log_formatted(level::TUI_DEBUG, fmt, args);
  va_end(args);
}

void info(char const *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  log_formatted(level::TUI_INFO, fmt, args);
  va_end(args);
}

void warn(char const *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  log_formatted(level::TUI_WARN, fmt, args);
  va_end(args);
}

void error(char const *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  log_formatted(level::TUI_ERROR, fmt, args);
  va_end(args);
}

void print_stdout(char const *fmt, ...) {
  if (!s_tui.initialized || !fmt) { return; }

  std::string buffer(1024, '\0');

  va_list args;
  va_start(args, fmt);
  va_list args_copy;
  va_copy(args_copy, args);
  int written{ std::vsnprintf(buffer.data(), buffer.size(), fmt, args) };
  va_end(args);

  if (written <= 0) {
    va_end(args_copy);
    return;
  }

  if (static_cast<std::size_t>(written) >= buffer.size()) {
    buffer.resize(static_cast<std::size_t>(written) + 1);
    written = std::vsnprintf(buffer.data(), buffer.size(), fmt, args_copy);
  }
  va_end(args_copy);

  if (written <= 0) { return; }
  buffer.resize(static_cast<std::size_t>(written));

  {
    std::lock_guard<std::mutex> lock{ s_tui.mutex };
    s_tui.messages.push(log_entry{ stdout_event{ .message = std::move(buffer) } });
  }
  s_tui.cv.notify_one();
}

section_handle section_create() {
  if (!s_progress.enabled) { return 0; }  // Skip if disabled

  std::lock_guard lock{ s_tui.mutex };

  unsigned const handle{ s_progress.next_handle++ };
  s_progress.sections.push_back(
      section_state{ .handle = handle, .cached_frame = {}, .last_fallback_output = {} });

  return handle;
}

void section_set_display(section_handle h, std::string text) {
  if (h == 0 || !s_progress.enabled) { return; }

  std::lock_guard lock{ s_tui.mutex };

  if (auto const it{
          std::ranges::find_if(s_progress.sections,
                               [h](auto const &sec) { return sec.handle == h; }) };
      it != s_progress.sections.end()) {
    it->cached_frame.display = text;  // a live row picks it up on the next render
    it->display = std::move(text);
  }
}

namespace {

// Frame and completion flag in one critical section: a render tick between two calls
// would print an outcome row its caller also prints.
void set_section_content(section_handle h, section_frame const &frame, bool complete) {
  if (h == 0 || !s_progress.enabled) { return; }

  bool const ansi{ is_ansi_supported() };
  auto const now{ get_now() };
  bool queued{ false };

  {
    std::lock_guard lock{ s_tui.mutex };

    auto const it{ std::ranges::find_if(s_progress.sections, [h](auto const &sec) {
      return sec.handle == h;
    }) };
    if (it == s_progress.sections.end()) { return; }

    it->complete = it->complete || complete;
    it->cached_frame = frame;
    it->cached_frame.display = it->display;
    it->has_content = true;
    // Only a row that publishes a frame sets the columns. A warm-cache package is deleted
    // at completion having drawn nothing, and must not pad the row that did.
    s_progress.max_label_width =
        std::max(s_progress.max_label_width, measure_label_width(frame));
    s_progress.max_display_width =
        std::max(s_progress.max_display_width, display_columns(it->display));

    // A terminal frame is the row's last word. Off a TTY the renderer only samples on a
    // timer, so a step that finishes between two ticks loses its final frame entirely --
    // emit it here, and record it so that renderer does not say it twice.
    if (frame.terminal && !ansi) {
      std::string text{ render_section_frame_fallback(it->cached_frame, now) };
      if (text != it->last_fallback_output) {
        it->last_fallback_output = text;
        it->last_fallback_print_time = now;
        ++it->fallback_writes;
        s_tui.messages.push(log_entry{ section_line_event{ .text = std::move(text) } });
        queued = true;
      }
    }
  }

  if (queued) { s_tui.cv.notify_one(); }
}

}  // namespace

void section_set_content(section_handle h, section_frame const &frame) {
  set_section_content(h, frame, false);
}

void section_set_outcome(section_handle h, section_frame const &frame) {
  set_section_content(h, frame, true);
}

void section_commit(section_handle h) {
  if (h == 0 || !s_progress.enabled) { return; }

  bool const ansi{ is_ansi_supported() };
  int const width{ get_terminal_width() };
  auto const now{ get_now() };

  {
    std::lock_guard lock{ s_tui.mutex };

    auto const it{ std::ranges::find_if(s_progress.sections, [h](auto const &sec) {
      return sec.handle == h;
    }) };
    if (it == s_progress.sections.end()) { return; }

    if (it->has_content) {
      std::string text{ render_section_frame(
          it->cached_frame,
          row_widths{ s_progress.max_label_width, s_progress.max_display_width },
          width,
          ansi,
          now) };
      if (ansi) { text = truncate_frame_to_width(text, width); }

      // Off a TTY the row is already scrollback: the fallback renderer prints each frame
      // as it lands, and a complete row's word is spoken by its caller instead.
      bool const already_said{ !ansi &&
                               (it->complete || text == it->last_fallback_output) };
      if (!already_said) {
        s_tui.messages.push(log_entry{ section_line_event{ .text = std::move(text) } });
      }
    }

    s_progress.sections.erase(it);  // retired: the committed line is the row's record
  }

  s_tui.cv.notify_one();
}

void flush() {
  if (!s_tui.initialized) { return; }
  render_once();
  emit_flush();
  std::fflush(stdout);
}

void sections_clear() {
  if (!s_progress.enabled) { return; }

  std::lock_guard lock{ s_tui.mutex };
  s_progress.sections.clear();
}

void section_delete(section_handle h) {
  if (h == 0 || !s_progress.enabled) { return; }

  std::lock_guard lock{ s_tui.mutex };

  auto it{ std::ranges::find_if(s_progress.sections,
                                [h](auto const &sec) { return sec.handle == h; }) };
  if (it != s_progress.sections.end()) { s_progress.sections.erase(it); }
}

bool section_has_content(section_handle h) {
  if (h == 0 || !s_progress.enabled) { return false; }

  std::lock_guard lock{ s_tui.mutex };

  auto it{ std::ranges::find_if(s_progress.sections,
                                [h](auto const &sec) { return sec.handle == h; }) };
  return it != s_progress.sections.end() && it->has_content;
}

void pause_from_signal() noexcept {
  s_progress.paused = true;
  for (int i{ 0 }; i < 200 && s_progress.painting; ++i) {  // a terminal may be stuck
    std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
  }
  if (!s_progress.cursor_hidden.exchange(false)) { return; }
  constexpr char kRestore[]{ "\x1b[?7h\x1b[?25h" };  // kAnsiEnableWrap, kAnsiShowCursor
#ifdef _WIN32
  DWORD written{ 0 };  // required of a synchronous write
  ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE),
              kRestore,
              sizeof(kRestore) - 1,
              &written,
              nullptr);
#else
  [[maybe_unused]] auto const n{ ::write(STDERR_FILENO, kRestore, sizeof(kRestore) - 1) };
#endif
}

void resume_from_signal() noexcept { s_progress.paused = false; }

void acquire_interactive_mode() {
  s_progress.interactive_mutex.lock();  // a frame in flight finishes; none starts after
  pause_rendering();
}

void release_interactive_mode() { s_progress.interactive_mutex.unlock(); }

interactive_mode_guard::interactive_mode_guard() { acquire_interactive_mode(); }

interactive_mode_guard::~interactive_mode_guard() { release_interactive_mode(); }

void set_output_handler(std::function<void(std::string_view)> handler) {
  if (!s_tui.initialized) {
    throw std::logic_error{ "envy::tui::set_output_handler called before init" };
  }

  if (s_tui.worker.joinable() || s_tui.stop_requested) {
    throw std::logic_error{ "envy::tui::set_output_handler called while running" };
  }

  std::lock_guard<std::mutex> lock{ s_tui.mutex };
  s_tui.output_handler = std::move(handler);
}

scope::scope(std::optional<level> threshold, bool decorated_logging) {
  if (!s_tui.initialized) { return; }
  run(std::move(threshold), decorated_logging);
  active = true;
}

scope::~scope() {
  if (active) { shutdown(); }
}

log_ctx_scope::log_ctx_scope(std::string identity) : previous_{ s_log_ctx } {
  s_log_ctx = std::move(identity);
}

log_ctx_scope::~log_ctx_scope() { s_log_ctx = std::move(previous_); }

std::string const &log_ctx() { return s_log_ctx; }

#ifdef ENVY_UNIT_TEST
namespace test {
std::string render_section_frame(section_frame const &frame) {
  int const width{ g_terminal_width > 0 ? g_terminal_width : 80 };
  auto const now{ g_now.time_since_epoch().count() > 0
                      ? g_now
                      : std::chrono::steady_clock::now() };
  return ::render_section_frame(frame,
                                { measure_label_width(frame), frame.display.size() },
                                width,
                                g_isatty,
                                now);
}

int paint_live_region(std::vector<section_frame> const &frames,
                      int last_line_count,
                      bool final_paint) {
  std::vector<section_state> sections;
  std::size_t label_width{ 0 };
  for (auto const &frame : frames) {
    sections.push_back({ .handle = 0, .cached_frame = frame, .has_content = true });
    label_width = std::max(label_width, measure_label_width(frame));
  }
  return render_progress_sections_ansi(sections,
                                       { label_width, 0 },
                                       last_line_count,
                                       g_terminal_width > 0 ? g_terminal_width : 80,
                                       final_paint ? 0 : g_terminal_height,
                                       std::chrono::steady_clock::now());
}

std::string render_section_frame(section_frame const &frame,
                                 std::size_t label_width,
                                 std::size_t display_width) {
  int const width{ g_terminal_width > 0 ? g_terminal_width : 80 };
  auto const now{ g_now.time_since_epoch().count() ? g_now
                                                   : std::chrono::steady_clock::now() };
  return ::render_section_frame(frame,
                                { label_width, display_width },
                                width,
                                g_isatty,
                                now);
}

int calculate_visible_length(std::string_view str) {
  return ::calculate_visible_length(str);
}

std::string truncate_to_width_ansi_aware(std::string const &str, int target_width) {
  return ::truncate_to_width_ansi_aware(str, target_width);
}

std::string pad_to_width(std::string const &str, int target_width) {
  return ::pad_to_width(str, target_width);
}
}  // namespace test
#endif

namespace {
std::size_t measure_label_width_impl(section_frame const &frame, std::size_t indent) {
  std::size_t const len{ indent + frame.label.size() +
                         (frame.phase_label.empty() ? 0 : frame.phase_label.size() + 3) };

  return std::accumulate(frame.children.begin(),
                         frame.children.end(),
                         len,
                         [&](std::size_t acc, auto const &child) {
                           return std::max(acc,
                                           measure_label_width_impl(child, indent + 2));
                         });
}
}  // namespace

std::size_t measure_label_width(section_frame const &frame) {
  return measure_label_width_impl(frame, 0);
}

}  // namespace envy::tui
