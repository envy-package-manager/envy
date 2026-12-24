#include "tui.h"
#include "tui_actions.h"

#include "doctest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

TEST_CASE("tui init can only run once") {
  CHECK_THROWS_AS(envy::tui::init(), std::logic_error);
}

TEST_CASE("tui allows handler changes while idle") {
  CHECK_NOTHROW(envy::tui::set_output_handler([](std::string_view) {}));
  CHECK_NOTHROW(envy::tui::set_output_handler([](std::string_view) {}));
}

TEST_CASE("tui enforces run/shutdown sequencing") {
  auto const handler{ [](std::string_view) {} };
  CHECK_NOTHROW(envy::tui::set_output_handler(handler));
  CHECK_NOTHROW(envy::tui::run(envy::tui::level::TUI_INFO));
  CHECK_NOTHROW(envy::tui::shutdown());

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_THROWS_AS(envy::tui::set_output_handler(handler), std::logic_error);
  CHECK_THROWS_AS(envy::tui::run(std::nullopt), std::logic_error);

  CHECK_NOTHROW(envy::tui::shutdown());
  CHECK_THROWS_AS(envy::tui::shutdown(), std::logic_error);

  CHECK_NOTHROW(envy::tui::set_output_handler(handler));
}

namespace {

struct captured_output {
  std::vector<std::string> messages;

  // Everything the tui wrote, in order: scrollback lines and the live region's paint, the
  // same bytes a terminal would have received. The renderer emits a frame as a run of
  // small chunks (escape, text, escape), so content is what a test can assert on.
  std::string stream() const {
    std::string out;
    for (auto const &message : messages) { out += message; }
    return out;
  }

  captured_output() {
    envy::tui::sections_clear();  // the rows other tests' failed packages kept
    envy::tui::set_output_handler(
        [this](std::string_view value) { messages.emplace_back(value); });
  }

  ~captured_output() {
    try {
      envy::tui::set_output_handler([](std::string_view) {});
    } catch (std::logic_error const &error) {
      FAIL("set_output_handler should not throw during teardown: " << error.what());
    }
  }
};

}  // namespace

TEST_CASE_FIXTURE(captured_output,
                  "tui undecorated logs: info/debug raw, warn/error tagged") {
  REQUIRE(messages.empty());

  CHECK_NOTHROW(envy::tui::run(std::nullopt));

  envy::tui::debug("hello %s", "world");
  envy::tui::info("value %d", 42);
  envy::tui::warn("three %d", 3);
  envy::tui::error("boom");

  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 4);
  CHECK(messages[0] == "hello world\n");
  CHECK(messages[1] == "value 42\n");
  // Undecorated warn/error are marked compiler-style so they stand out.
  CHECK(messages[2] == "warning: three 3\n");
  CHECK(messages[3] == "error: boom\n");
}

TEST_CASE_FIXTURE(captured_output, "tui structured logs include prefix") {
  CHECK_NOTHROW(envy::tui::run(envy::tui::level::TUI_DEBUG, true));
  envy::tui::info("structured %d", 7);
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 1);
  auto const &line{ messages[0] };
  CHECK(line.find("[INF") != std::string::npos);
  CHECK(line.rfind("structured 7\n") ==
        line.size() - std::string("structured 7\n").size());
}

TEST_CASE_FIXTURE(captured_output, "tui severity filtering honors threshold") {
  CHECK_NOTHROW(envy::tui::run(envy::tui::level::TUI_WARN, true));
  envy::tui::debug("debug");
  envy::tui::info("info");
  envy::tui::warn("warn");
  envy::tui::error("error");
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 2);
  CHECK(messages[0].find("WRN") != std::string::npos);
  CHECK(messages[0].find("warn") != std::string::npos);
  CHECK(messages[1].find("ERR") != std::string::npos);
  CHECK(messages[1].find("error") != std::string::npos);

  messages.clear();
  CHECK_NOTHROW(envy::tui::run(envy::tui::level::TUI_INFO, true));
  envy::tui::debug("debug");
  envy::tui::info("info");
  CHECK_NOTHROW(envy::tui::shutdown());
  REQUIRE(messages.size() == 1);
  CHECK(messages[0].find("INF") != std::string::npos);
  CHECK(messages[0].find("info") != std::string::npos);
}

TEST_CASE_FIXTURE(captured_output, "tui trace events reach handler") {
  envy::tui::configure_trace_outputs(
      { { envy::tui::trace_output_type::std_err, std::nullopt } });
  CHECK_NOTHROW(envy::tui::run(envy::tui::level::TUI_DEBUG, false));

  envy::tui::trace(
      "demo.spec@v1",
      envy::trace_events::phase_start{ .phase = envy::pkg_phase::spec_fetch });

  CHECK_NOTHROW(envy::tui::shutdown());
  REQUIRE_FALSE(messages.empty());
  // configure_trace_outputs emits the trace_start header record first.
  CHECK(messages[0].find("trace_start") != std::string::npos);
  bool found{ false };
  for (auto const &msg : messages) {
    if (msg.find("phase_start") != std::string::npos &&
        msg.find("spec=demo.spec@v1") != std::string::npos) {
      found = true;
    }
  }
  CHECK(found);

  envy::tui::configure_trace_outputs({});
}

TEST_CASE("g_trace_enabled controls trace event processing") {
  // Initially disabled (no trace outputs configured)
  CHECK_FALSE(envy::tui::g_trace_enabled);

  // Enable stderr trace
  envy::tui::configure_trace_outputs(
      { { envy::tui::trace_output_type::std_err, std::nullopt } });
  CHECK(envy::tui::g_trace_enabled);

  // Disable trace
  envy::tui::configure_trace_outputs({});
  CHECK_FALSE(envy::tui::g_trace_enabled);

  // Enable file trace
  envy::tui::configure_trace_outputs(
      { { envy::tui::trace_output_type::file,
          std::filesystem::temp_directory_path() / "test_trace.jsonl" } });
  CHECK(envy::tui::g_trace_enabled);

  // Disable again
  envy::tui::configure_trace_outputs({});
  CHECK_FALSE(envy::tui::g_trace_enabled);

  // Enable both
  envy::tui::configure_trace_outputs(
      { { envy::tui::trace_output_type::std_err, std::nullopt },
        { envy::tui::trace_output_type::file,
          std::filesystem::temp_directory_path() / "test_trace2.jsonl" } });
  CHECK(envy::tui::g_trace_enabled);

  // Cleanup
  envy::tui::configure_trace_outputs({});
}

TEST_CASE("ENVY_TRACE respects g_trace_enabled") {
  envy::tui::configure_trace_outputs({});
  CHECK_FALSE(envy::tui::g_trace_enabled);

  // These should not crash even when trace is disabled
  ENVY_TRACE(phase_blocked,
             "r1",
             .blocked_at_phase = envy::pkg_phase::pkg_check,
             .waiting_for = "dep",
             .target_phase = envy::pkg_phase::completion);
  ENVY_TRACE(dependency_added,
             "parent",
             .dependency = "child",
             .needed_by = envy::pkg_phase::pkg_fetch);

  // Enable trace and verify events can be emitted
  envy::tui::configure_trace_outputs(
      { { envy::tui::trace_output_type::std_err, std::nullopt } });
  CHECK(envy::tui::g_trace_enabled);

  CHECK_NOTHROW(envy::tui::run(envy::tui::level::TUI_DEBUG, false));
  ENVY_TRACE(phase_start, "test", .phase = envy::pkg_phase::spec_fetch);
  CHECK_NOTHROW(envy::tui::shutdown());

  envy::tui::configure_trace_outputs({});
}

TEST_CASE("trace file output writes JSONL format") {
  auto const trace_path{ std::filesystem::temp_directory_path() /
                         "envy_test_trace.jsonl" };

  // Clean up any existing file
  std::error_code ec;
  std::filesystem::remove(trace_path, ec);

  envy::tui::configure_trace_outputs(
      { { envy::tui::trace_output_type::file, trace_path } });
  CHECK(envy::tui::g_trace_enabled);

  CHECK_NOTHROW(envy::tui::run(envy::tui::level::TUI_DEBUG, false));

  // Emit various trace events
  envy::tui::trace(
      "test@v1",
      envy::trace_events::phase_start{ .phase = envy::pkg_phase::spec_fetch });
  envy::tui::trace(
      "parent@v1",
      envy::trace_events::dependency_added{ .dependency = "child@v2",
                                            .needed_by = envy::pkg_phase::pkg_fetch });
  envy::tui::trace(
      "test@v1",
      envy::trace_events::cache_hit{ .cache_key = "test-key", .pkg_path = "/cache/test" });

  CHECK_NOTHROW(envy::tui::shutdown());

  // Verify file exists and contains JSON
  REQUIRE(std::filesystem::exists(trace_path));

  std::ifstream file{ trace_path };
  REQUIRE(file.is_open());

  std::vector<std::string> lines;
  std::string line;
  while (std::getline(file, line)) {
    if (!line.empty()) { lines.push_back(line); }
  }
  file.close();

  // Header record + 3 events
  REQUIRE(lines.size() >= 4);
  CHECK(lines[0].find("\"event\":\"trace_start\"") != std::string::npos);
  CHECK(lines[0].find("\"schema\":") != std::string::npos);

  // Each line is a JSON object with envelope keys; seq strictly increasing
  long last_seq{ -1 };
  for (auto const &json_line : lines) {
    CHECK(json_line.find("\"seq\":") != std::string::npos);
    CHECK(json_line.find("\"ts\":") != std::string::npos);
    CHECK(json_line.find("\"tid\":") != std::string::npos);
    CHECK(json_line.find("\"event\":") != std::string::npos);
    CHECK(json_line[0] == '{');
    CHECK(json_line[json_line.size() - 1] == '}');
    auto const seq_pos{ json_line.find("\"seq\":") + 6 };
    long const seq{ std::stol(json_line.substr(seq_pos)) };
    CHECK(seq > last_seq);
    last_seq = seq;
  }

  // Verify specific events
  bool found_phase_start{ false };
  bool found_dependency_added{ false };
  bool found_cache_hit{ false };

  for (auto const &json_line : lines) {
    if (json_line.find("\"event\":\"phase_start\"") != std::string::npos &&
        json_line.find("\"spec\":\"test@v1\"") != std::string::npos) {
      found_phase_start = true;
    }
    if (json_line.find("\"event\":\"dependency_added\"") != std::string::npos &&
        json_line.find("\"spec\":\"parent@v1\"") != std::string::npos) {
      found_dependency_added = true;
    }
    if (json_line.find("\"event\":\"cache_hit\"") != std::string::npos &&
        json_line.find("\"cache_key\":\"test-key\"") != std::string::npos) {
      found_cache_hit = true;
    }
  }

  CHECK(found_phase_start);
  CHECK(found_dependency_added);
  CHECK(found_cache_hit);

  // Cleanup
  std::filesystem::remove(trace_path, ec);
  envy::tui::configure_trace_outputs({});
}

TEST_CASE_FIXTURE(captured_output, "trace multiple outputs simultaneously") {
  auto const trace_path{ std::filesystem::temp_directory_path() /
                         "envy_test_multi_trace.jsonl" };

  // Clean up any existing file
  std::error_code ec;
  std::filesystem::remove(trace_path, ec);

  // Configure both stderr and file output
  envy::tui::configure_trace_outputs(
      { { envy::tui::trace_output_type::std_err, std::nullopt },
        { envy::tui::trace_output_type::file, trace_path } });
  CHECK(envy::tui::g_trace_enabled);

  CHECK_NOTHROW(envy::tui::run(envy::tui::level::TUI_DEBUG, false));

  // Emit trace event
  envy::tui::trace("multi@v1",
                   envy::trace_events::phase_complete{ .phase = envy::pkg_phase::pkg_build,
                                                       .duration_ms = 123 });

  CHECK_NOTHROW(envy::tui::shutdown());

  // Verify stderr output (human-readable)
  REQUIRE_FALSE(messages.empty());
  bool found_stderr{ false };
  for (auto const &msg : messages) {
    if (msg.find("phase_complete") != std::string::npos &&
        msg.find("spec=multi@v1") != std::string::npos) {
      found_stderr = true;
      break;
    }
  }
  CHECK(found_stderr);

  // Verify file output (JSON)
  REQUIRE(std::filesystem::exists(trace_path));

  std::ifstream file{ trace_path };
  REQUIRE(file.is_open());

  bool found_file{ false };
  std::string line;
  while (std::getline(file, line)) {
    if (line.find("\"event\":\"phase_complete\"") != std::string::npos &&
        line.find("\"spec\":\"multi@v1\"") != std::string::npos &&
        line.find("\"duration_ms\":123") != std::string::npos) {
      found_file = true;
      break;
    }
  }
  file.close();

  CHECK(found_file);

  // Cleanup
  std::filesystem::remove(trace_path, ec);
  envy::tui::configure_trace_outputs({});
}

TEST_CASE("configure_trace_outputs rejects multiple file outputs") {
  auto const path1{ std::filesystem::temp_directory_path() / "trace1.jsonl" };
  auto const path2{ std::filesystem::temp_directory_path() / "trace2.jsonl" };

  CHECK_THROWS_AS(envy::tui::configure_trace_outputs(
                      { { envy::tui::trace_output_type::file, path1 },
                        { envy::tui::trace_output_type::file, path2 } }),
                  std::logic_error);

  // Ensure cleanup in case of test failure
  envy::tui::configure_trace_outputs({});
}

// Progress section tests

#ifdef ENVY_UNIT_TEST

TEST_CASE("progress section line counting with text stream") {
  envy::tui::test::g_terminal_width = 80;
  envy::tui::test::g_isatty = true;
  auto const now{ std::chrono::steady_clock::now() };
  envy::tui::test::g_now = now;

  envy::tui::section_frame const frame{ .label = "pkg@v1",
                                        .content = envy::tui::text_stream_data{
                                            .lines = { "line1", "line2", "line3" },
                                            .start_time = now } };

  std::string const output{ envy::tui::test::render_section_frame(frame) };

  // Should have: 1 header line + 3 content lines = 4 lines total
  int const line_count{ static_cast<int>(std::count(output.begin(), output.end(), '\n')) };
  CHECK(line_count == 4);
}

TEST_CASE("grouped render ansi") {
  envy::tui::test::g_terminal_width = 80;
  envy::tui::test::g_isatty = true;
  auto const now{ std::chrono::steady_clock::now() };
  envy::tui::test::g_now = now;

  envy::tui::section_frame parent{
    .label = "pkg",
    .content = envy::tui::progress_data{ .percent = 50.0, .status = "fetch" },
    .phase_label = ""
  };
  parent.children.push_back(envy::tui::section_frame{
      .label = "ninja.git",
      .content = envy::tui::progress_data{ .percent = 20.0, .status = "20%" } });
  parent.children.push_back(envy::tui::section_frame{
      .label = "googletest.git",
      .content = envy::tui::progress_data{ .percent = 80.0, .status = "80%" } });

  std::string const output{ envy::tui::test::render_section_frame(parent) };

  CHECK(output.find("pkg") != std::string::npos);
  CHECK(output.find("fetch") != std::string::npos);
  CHECK(output.find("  ninja.git") != std::string::npos);
  CHECK(output.find("  googletest.git") != std::string::npos);
}

TEST_CASE("grouped render fallback") {
  envy::tui::test::g_terminal_width = 80;
  envy::tui::test::g_isatty = false;
  auto const now{ std::chrono::steady_clock::now() };
  envy::tui::test::g_now = now;

  envy::tui::section_frame parent{
    .label = "pkg",
    .content = envy::tui::progress_data{ .percent = 50.0, .status = "fetch" },
    .phase_label = ""
  };
  parent.children.push_back(envy::tui::section_frame{
      .label = "ninja.git",
      .content = envy::tui::progress_data{ .percent = 20.0, .status = "20%" } });

  std::string const output{ envy::tui::test::render_section_frame(parent) };

  CHECK(output.find("pkg") != std::string::npos);
  CHECK(output.find("fetch") != std::string::npos);
  CHECK(output.find("  ninja.git") != std::string::npos);
}

TEST_CASE("interactive_mode_guard RAII") {
  {
    envy::tui::interactive_mode_guard guard;
    // Mutex is locked, rendering paused
  }
  // Mutex is unlocked, rendering resumed (destructor ran)

  // If we can create another guard without deadlock, RAII worked
  { envy::tui::interactive_mode_guard guard2; }
}

TEST_CASE("no frame hides the cursor a signal handler has shown") {
  bool const was_tty{ std::exchange(envy::tui::test::g_isatty, true) };
  std::atomic<int> hides{ 0 };
  envy::tui::set_output_handler([&](std::string_view bytes) {
    if (bytes == "\x1b[?25l") { ++hides; }
  });
  auto const hidden{ [&](int times, std::chrono::milliseconds budget) {
    auto const deadline{ std::chrono::steady_clock::now() + budget };
    while (hides < times && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
    }
    return hides >= times;
  } };

  envy::tui::run(envy::tui::level::TUI_INFO);
  auto const row{ envy::tui::section_create() };
  envy::tui::section_set_content(row,
                                 { .label = "[local.a@v1]",
                                   .content = envy::tui::spinner_data{
                                       .text = "busy",
                                       .start_time = std::chrono::steady_clock::now() } });
  CHECK(hidden(1, std::chrono::seconds{ 3 }));
  envy::tui::pause_from_signal();
  CHECK_FALSE(hidden(2, std::chrono::milliseconds{ 200 }));
  envy::tui::resume_from_signal();
  CHECK(hidden(2, std::chrono::seconds{ 3 }));

  envy::tui::section_delete(row);
  envy::tui::shutdown();
  envy::tui::set_output_handler([](std::string_view) {});
  envy::tui::test::g_isatty = was_tty;
}

TEST_CASE("interactive_mode_guard exception safety") {
  bool exception_thrown{ false };

  try {
    envy::tui::interactive_mode_guard guard;
    exception_thrown = true;
    throw std::runtime_error{ "test exception" };
  } catch (std::runtime_error const &) {}

  CHECK(exception_thrown);

  // If we can acquire the guard again, the mutex was properly released
  { envy::tui::interactive_mode_guard guard2; }
}

TEST_CASE("serialized interactive mode") {
  std::mutex sync_mutex;
  std::condition_variable sync_cv;
  std::atomic<int> counter{ 0 };
  bool t1_acquired{ false };
  bool t2_attempting{ false };

  std::thread t1{ [&]() {
    envy::tui::interactive_mode_guard guard;
    counter++;

    {  // Signal t2 that we've acquired
      std::lock_guard lock{ sync_mutex };
      t1_acquired = true;
    }
    sync_cv.notify_one();

    {  // Wait for t2 to signal it's attempting to acquire
      std::unique_lock lock{ sync_mutex };
      sync_cv.wait(lock, [&] { return t2_attempting; });
    }

    // t2 is now blocked on acquire - verify counter hasn't incremented
    CHECK(counter == 1);

    // Release guard (t2 will unblock)
  } };

  std::thread t2{ [&]() {
    {  // Wait for t1 to acquire
      std::unique_lock lock{ sync_mutex };
      sync_cv.wait(lock, [&] { return t1_acquired; });
    }

    {  // Signal that we're about to attempt acquire (will block)
      std::lock_guard lock{ sync_mutex };
      t2_attempting = true;
    }
    sync_cv.notify_one();

    // This blocks until t1 releases
    envy::tui::interactive_mode_guard guard;
    counter++;
    CHECK(counter == 2);
  } };

  t1.join();
  t2.join();

  CHECK(counter == 2);
}

// ============================================================================
// ANSI-aware visible length and padding tests
// ============================================================================

TEST_CASE("calculate_visible_length - plain text") {
  CHECK(envy::tui::test::calculate_visible_length("") == 0);
  CHECK(envy::tui::test::calculate_visible_length("a") == 1);
  CHECK(envy::tui::test::calculate_visible_length("hello") == 5);
  CHECK(envy::tui::test::calculate_visible_length("hello world") == 11);
  CHECK(envy::tui::test::calculate_visible_length("123456789") == 9);
}

TEST_CASE("calculate_visible_length - single ANSI escape") {
  // Red text: ESC[31m
  CHECK(envy::tui::test::calculate_visible_length("\x1b[31m") == 0);
  CHECK(envy::tui::test::calculate_visible_length("\x1b[31mred") == 3);
  CHECK(envy::tui::test::calculate_visible_length("text\x1b[0m") == 4);
  CHECK(envy::tui::test::calculate_visible_length("\x1b[31mred\x1b[0m") == 3);
}

TEST_CASE("calculate_visible_length - multiple ANSI escapes") {
  // Bold red: ESC[1;31m
  CHECK(envy::tui::test::calculate_visible_length("\x1b[1;31mbold red\x1b[0m") == 8);

  // Multiple colors
  CHECK(envy::tui::test::calculate_visible_length("\x1b[31mred\x1b[32mgreen\x1b[0m") == 8);

  // Complex formatting
  std::string complex = "\x1b[1m\x1b[31mBold Red\x1b[0m Normal \x1b[32mGreen\x1b[0m";
  CHECK(envy::tui::test::calculate_visible_length(complex) ==
        21);  // "Bold Red Normal Green"
}

TEST_CASE("calculate_visible_length - only ANSI codes") {
  CHECK(envy::tui::test::calculate_visible_length("\x1b[31m\x1b[0m") == 0);
  CHECK(envy::tui::test::calculate_visible_length("\x1b[1;31;42m") == 0);
}

TEST_CASE("calculate_visible_length - mixed content") {
  // Progress bar with colors: [[package]] 50%
  std::string colored = "\x1b[1m[[package]]\x1b[0m \x1b[32m50%\x1b[0m";
  CHECK(envy::tui::test::calculate_visible_length(colored) == 15);  // "[[package]] 50%"

  // Real-world TUI output
  std::string progress = "[[arm.gcc@v2]] \x1b[32mBuilding...\x1b[0m [=====>    ] 50.0%";
  CHECK(envy::tui::test::calculate_visible_length(progress) == 45);
}

TEST_CASE("calculate_visible_length - incomplete ANSI sequence") {
  // Incomplete sequences stay in escape mode (waiting for 'm' terminator)
  CHECK(envy::tui::test::calculate_visible_length("\x1b[") ==
        0);  // Started but not finished
  CHECK(envy::tui::test::calculate_visible_length("\x1b[31") ==
        0);  // Still in escape, no 'm' yet
  CHECK(envy::tui::test::calculate_visible_length("text\x1b[") ==
        4);  // "text" visible, then incomplete escape
}

TEST_CASE("calculate_visible_length - ESC without bracket") {
  // ESC character without [ should count ESC as visible
  CHECK(envy::tui::test::calculate_visible_length("\x1b"
                                                  "text") == 5);  // ESC + "text"
  CHECK(envy::tui::test::calculate_visible_length("a\x1b"
                                                  "b") == 3);  // "a" + ESC + "b"
}

TEST_CASE("calculate_visible_length - unicode and special chars") {
  // Regular ASCII punctuation and symbols
  CHECK(envy::tui::test::calculate_visible_length("[](){}<>") == 8);
  CHECK(envy::tui::test::calculate_visible_length("!@#$%^&*") == 8);
  CHECK(envy::tui::test::calculate_visible_length("  spaces  ") == 10);
  CHECK(envy::tui::test::calculate_visible_length("\t\ttabs\t") ==
        28);  // tabs count as 8 columns: 8+8+4+8=28
}

TEST_CASE("pad_to_width - plain text shorter than width") {
  CHECK(envy::tui::test::pad_to_width("hello", 10) == "hello     ");
  CHECK(envy::tui::test::pad_to_width("a", 5) == "a    ");
  CHECK(envy::tui::test::pad_to_width("", 3) == "   ");
}

TEST_CASE("pad_to_width - plain text equal to width") {
  CHECK(envy::tui::test::pad_to_width("hello", 5) == "hello");
  CHECK(envy::tui::test::pad_to_width("exact", 5) == "exact");
}

TEST_CASE("pad_to_width - plain text longer than width") {
  // Now truncates to fit within width
  CHECK(envy::tui::test::pad_to_width("hello world", 5) == "hello");
  CHECK(envy::tui::test::pad_to_width("toolong", 3) == "too");
}

TEST_CASE("pad_to_width - width zero and negative") {
  // Zero or negative width truncates to empty (nothing fits)
  CHECK(envy::tui::test::pad_to_width("text", 0) == "");
  CHECK(envy::tui::test::pad_to_width("text", -5) == "");
  CHECK(envy::tui::test::pad_to_width("", 0) == "");
}

TEST_CASE("pad_to_width - ANSI colored text") {
  std::string red = "\x1b[31mred\x1b[0m";
  std::string padded = envy::tui::test::pad_to_width(red, 10);

  // Should be: "\x1b[31mred\x1b[0m       " (3 visible chars + 7 spaces)
  CHECK(padded.size() == red.size() + 7);
  CHECK(envy::tui::test::calculate_visible_length(padded) == 10);
  CHECK(padded.starts_with("\x1b[31mred\x1b[0m"));
  CHECK(padded.ends_with("       "));
}

TEST_CASE("pad_to_width - multiple ANSI sequences") {
  std::string multicolor = "\x1b[31mred\x1b[32mgreen\x1b[0m";  // visible: "redgreen" = 8
  std::string padded = envy::tui::test::pad_to_width(multicolor, 12);

  CHECK(envy::tui::test::calculate_visible_length(padded) == 12);
  CHECK(padded.starts_with(multicolor));
  CHECK(padded.ends_with("    "));  // 4 spaces
}

TEST_CASE("pad_to_width - complex formatting") {
  // Bold red text: ESC[1;31m ... ESC[0m
  std::string formatted = "\x1b[1;31mBold\x1b[0m";  // visible: "Bold" = 4
  std::string padded = envy::tui::test::pad_to_width(formatted, 10);

  CHECK(envy::tui::test::calculate_visible_length(padded) == 10);
  CHECK(padded.starts_with(formatted));
}

TEST_CASE("pad_to_width - only ANSI codes") {
  std::string only_ansi = "\x1b[31m\x1b[0m";  // visible: 0
  std::string padded = envy::tui::test::pad_to_width(only_ansi, 5);

  CHECK(envy::tui::test::calculate_visible_length(padded) == 5);
  CHECK(padded == only_ansi + "     ");
}

TEST_CASE("pad_to_width - real-world progress bar") {
  // Simulate: [[package]] Building... [=====>    ] 50.0%
  std::string bar = "\x1b[1m[[pkg]]\x1b[0m Build [==>  ] \x1b[32m50%\x1b[0m";
  // Visible: "[[pkg]] Build [==>  ] 50%" = 25 chars (7 + 15 + 3)

  int visible = envy::tui::test::calculate_visible_length(bar);
  CHECK(visible == 25);

  std::string padded = envy::tui::test::pad_to_width(bar, 80);
  CHECK(envy::tui::test::calculate_visible_length(padded) == 80);
  CHECK(padded.starts_with(bar));
  CHECK(padded.size() == bar.size() + (80 - 25));
}

TEST_CASE("pad_to_width - nested ANSI sequences") {
  // Some terminals support nested formatting
  std::string nested = "\x1b[1m\x1b[31mbold red\x1b[0m\x1b[0m";  // visible: "bold red" = 8
  std::string padded = envy::tui::test::pad_to_width(nested, 15);

  CHECK(envy::tui::test::calculate_visible_length(padded) == 15);
  CHECK(padded.starts_with(nested));
  CHECK(padded.ends_with("       "));  // 7 spaces
}

TEST_CASE("pad_to_width - interleaved text and ANSI") {
  std::string interleaved = "a\x1b[31mb\x1b[0mc\x1b[32md\x1b[0me";  // visible: "abcde" = 5
  std::string padded = envy::tui::test::pad_to_width(interleaved, 10);

  CHECK(envy::tui::test::calculate_visible_length(padded) == 10);
  CHECK(padded.starts_with(interleaved));
  CHECK(padded.ends_with("     "));
}

TEST_CASE("pad_to_width - edge case empty with width") {
  std::string padded = envy::tui::test::pad_to_width("", 5);
  CHECK(padded == "     ");
  CHECK(envy::tui::test::calculate_visible_length(padded) == 5);
}

TEST_CASE("pad_to_width - preserves exact ANSI codes") {
  // Verify that padding doesn't modify the original ANSI content
  std::string original = "\x1b[38;5;214mOrange\x1b[0m";  // 256-color orange
  std::string padded = envy::tui::test::pad_to_width(original, 15);

  CHECK(padded.substr(0, original.size()) == original);
  CHECK(envy::tui::test::calculate_visible_length(padded) == 15);
}

TEST_CASE("calculate_visible_length - stress test long string") {
  // Build a long string with many ANSI sequences
  std::string long_str;
  for (int i = 0; i < 100; ++i) {
    long_str += "\x1b[31m" + std::string(10, 'a' + (i % 26)) + "\x1b[0m";
  }
  // Expected: 100 * 10 = 1000 visible chars
  CHECK(envy::tui::test::calculate_visible_length(long_str) == 1000);

  std::string padded = envy::tui::test::pad_to_width(long_str, 1200);
  CHECK(envy::tui::test::calculate_visible_length(padded) == 1200);
}

TEST_CASE("pad_to_width - idempotent when already at width") {
  std::string text = "exactly ten!";  // 12 chars
  std::string first_pad = envy::tui::test::pad_to_width(text, 12);
  std::string second_pad = envy::tui::test::pad_to_width(first_pad, 12);

  CHECK(first_pad == text);
  CHECK(second_pad == text);
  CHECK(first_pad == second_pad);
}

TEST_CASE("calculate_visible_length - all escape sequences end with 'm'") {
  // Verify we correctly identify 'm' as terminator for all SGR sequences
  std::vector<std::string> sequences = {
    "\x1b[0m",               // Reset
    "\x1b[1m",               // Bold
    "\x1b[2m",               // Dim
    "\x1b[3m",               // Italic
    "\x1b[4m",               // Underline
    "\x1b[31m",              // Red
    "\x1b[1;31m",            // Bold red
    "\x1b[38;5;214m",        // 256-color
    "\x1b[38;2;255;128;0m",  // RGB color
  };

  for (auto const &seq : sequences) {
    CHECK(envy::tui::test::calculate_visible_length(seq) == 0);
    CHECK(envy::tui::test::calculate_visible_length(seq + "text") == 4);
  }
}

// ============================================================================
// ANSI-aware truncation tests
// ============================================================================

TEST_CASE("truncate_to_width_ansi_aware - plain text shorter than width") {
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("hello", 10) == "hello");
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("ab", 5) == "ab");
}

TEST_CASE("truncate_to_width_ansi_aware - plain text exact width") {
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("hello", 5) == "hello");
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("12345", 5) == "12345");
}

TEST_CASE("truncate_to_width_ansi_aware - plain text longer than width") {
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("hello world", 5) == "hello");
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("abcdefghij", 3) == "abc");
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("1234567890", 7) == "1234567");
}

TEST_CASE("truncate_to_width_ansi_aware - width zero") {
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("hello", 0) == "");
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("", 0) == "");
}

TEST_CASE("truncate_to_width_ansi_aware - empty string") {
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("", 10) == "");
}

TEST_CASE("truncate_to_width_ansi_aware - ANSI at end preserved") {
  // "hello" (5 chars) + reset code
  std::string s = "hello\x1b[0m";
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 5) == s);
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 10) == s);
}

TEST_CASE("truncate_to_width_ansi_aware - ANSI at start preserved") {
  std::string s = "\x1b[31mhello";  // Red "hello"
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 5) == s);
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 3) == "\x1b[31mhel");
}

TEST_CASE("truncate_to_width_ansi_aware - ANSI in middle preserved") {
  std::string s = "hel\x1b[31mlo world";  // "hel" + red + "lo world"
  std::string result = envy::tui::test::truncate_to_width_ansi_aware(s, 5);
  CHECK(result == "hel\x1b[31mlo");
  CHECK(envy::tui::test::calculate_visible_length(result) == 5);
}

TEST_CASE("truncate_to_width_ansi_aware - multiple ANSI codes") {
  std::string s = "\x1b[1m\x1b[31mBold Red Text\x1b[0m";  // Bold red "Bold Red Text"
  std::string result = envy::tui::test::truncate_to_width_ansi_aware(s, 8);
  CHECK(result == "\x1b[1m\x1b[31mBold Red");
  CHECK(envy::tui::test::calculate_visible_length(result) == 8);
}

TEST_CASE("truncate_to_width_ansi_aware - truncate with ANSI code") {
  std::string s = "hello\x1b[31m world";  // "hello" + red + " world"
  // Truncate to 5: includes ANSI after "hello"
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 5) == "hello\x1b[31m");
  // Truncate to 6: includes ANSI + space
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 6) == "hello\x1b[31m ");
}

TEST_CASE("truncate_to_width_ansi_aware - very long line") {
  std::string long_line =
      "[[local.armgcc@r0]] 100% [====================] 276.57MB/276.57MB "
      "arm-gnu-toolchain-14.3.rel1-mingw-w64-x86_64-arm-none-eabi.zip";
  int width = 80;
  std::string result = envy::tui::test::truncate_to_width_ansi_aware(long_line, width);
  CHECK(envy::tui::test::calculate_visible_length(result) == width);
  CHECK(result.size() <= long_line.size());
}

TEST_CASE("truncate_to_width_ansi_aware - colored very long line") {
  std::string s =
      "\x1b[1m[[local.armgcc@r0]]\x1b[0m 100% "
      "[====================] 276.57MB/276.57MB "
      "\x1b[32marm-gnu-toolchain.zip\x1b[0m extra text";
  int width = 60;
  std::string result = envy::tui::test::truncate_to_width_ansi_aware(s, width);
  CHECK(envy::tui::test::calculate_visible_length(result) == width);
}

TEST_CASE("truncate_to_width_ansi_aware - only ANSI codes") {
  std::string s = "\x1b[31m\x1b[1m\x1b[0m";
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 5) == s);
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 0) == "");
}

TEST_CASE("truncate_to_width_ansi_aware - complete ANSI after truncation point") {
  // Complete ANSI sequences after truncation point should be included
  std::string s = "hello\x1b[31m world";  // "hello" + red code + " world"
  std::string result = envy::tui::test::truncate_to_width_ansi_aware(s, 5);
  // Should include the complete ANSI sequence after "hello"
  CHECK(result == "hello\x1b[31m");
  CHECK(envy::tui::test::calculate_visible_length(result) == 5);
}

TEST_CASE("pad_to_width - now truncates long lines") {
  // After our fix, pad_to_width should truncate lines that are too long
  std::string long_line = "This is a very long line that exceeds the terminal width";
  std::string result = envy::tui::test::pad_to_width(long_line, 20);
  CHECK(envy::tui::test::calculate_visible_length(result) == 20);
  CHECK(result == "This is a very long ");
}

TEST_CASE("pad_to_width - truncates colored long lines") {
  std::string s = "\x1b[31mThis is a very long colored line\x1b[0m that exceeds width";
  std::string result = envy::tui::test::pad_to_width(s, 15);
  CHECK(envy::tui::test::calculate_visible_length(result) == 15);
}

TEST_CASE("calculate_visible_length - handles tabs") {
  // Tabs count as 8 columns
  CHECK(envy::tui::test::calculate_visible_length("\t") == 8);
  CHECK(envy::tui::test::calculate_visible_length("a\tb") ==
        10);  // a + tab + b = 1 + 8 + 1
  CHECK(envy::tui::test::calculate_visible_length("\t\t") == 16);
  CHECK(envy::tui::test::calculate_visible_length("hello\tworld") ==
        18);  // 5 + 8 + 5 = 18
}

TEST_CASE("truncate_to_width_ansi_aware - handles tabs") {
  // Tab counts as 8 columns, so should be truncated
  std::string s = "hello\tworld";  // 5 + 8 + 5 = 18 columns
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 13) == "hello\t");  // 5 + 8 = 13
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 10) ==
        "hello");  // Tab would exceed, so truncate before it
  CHECK(envy::tui::test::truncate_to_width_ansi_aware(s, 5) == "hello");
  CHECK(envy::tui::test::truncate_to_width_ansi_aware("a\tb", 5) ==
        "a");  // 'a' fits, tab would exceed
}

TEST_CASE("pad_to_width - handles tabs") {
  // Tabs count as 8 columns
  std::string s = "a\tb";  // 1 + 8 + 1 = 10 columns
  CHECK(envy::tui::test::calculate_visible_length(envy::tui::test::pad_to_width(s, 10)) ==
        10);
  CHECK(envy::tui::test::pad_to_width(s, 10) == "a\tb");  // Exactly fits

  // Tab makes line too long, should truncate to just "a" then pad to 5
  std::string result = envy::tui::test::pad_to_width(s, 5);
  CHECK(result == "a    ");  // 'a' + 4 spaces = 5 visible chars
  CHECK(envy::tui::test::calculate_visible_length(result) == 5);
}

// ============================================================================
// section_delete tests
// ============================================================================

TEST_CASE("section_delete removes section") {
  auto const h{ envy::tui::section_create() };
  CHECK(h != envy::tui::kInvalidSection);

  envy::tui::section_set_content(
      h,
      envy::tui::section_frame{ .label = "test",
                                .content =
                                    envy::tui::static_text_data{ .text = "hello" } });
  CHECK(envy::tui::section_has_content(h));

  envy::tui::section_delete(h);
  CHECK_FALSE(envy::tui::section_has_content(h));
}

TEST_CASE("section_delete with invalid handle is a no-op") {
  // Should not crash or throw
  envy::tui::section_delete(envy::tui::kInvalidSection);
}

TEST_CASE("section_delete with nonexistent handle is a no-op") {
  envy::tui::section_delete(99999);
}

TEST_CASE("section_delete does not affect other sections") {
  auto const h1{ envy::tui::section_create() };
  auto const h2{ envy::tui::section_create() };

  envy::tui::section_set_content(
      h1,
      envy::tui::section_frame{ .label = "first",
                                .content = envy::tui::static_text_data{ .text = "a" } });
  envy::tui::section_set_content(
      h2,
      envy::tui::section_frame{ .label = "second",
                                .content = envy::tui::static_text_data{ .text = "b" } });

  CHECK(envy::tui::section_has_content(h1));
  CHECK(envy::tui::section_has_content(h2));

  envy::tui::section_delete(h1);
  CHECK_FALSE(envy::tui::section_has_content(h1));
  CHECK(envy::tui::section_has_content(h2));

  envy::tui::section_delete(h2);
  CHECK_FALSE(envy::tui::section_has_content(h2));
}

TEST_CASE("section_delete after set_outcome") {
  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_outcome(
      h,
      envy::tui::section_frame{ .label = "done",
                                .content =
                                    envy::tui::static_text_data{ .text = "finished" } });
  CHECK(envy::tui::section_has_content(h));

  envy::tui::section_delete(h);
  CHECK_FALSE(envy::tui::section_has_content(h));
}

TEST_CASE("section_delete double delete is a no-op") {
  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_content(
      h,
      envy::tui::section_frame{ .label = "test",
                                .content = envy::tui::static_text_data{ .text = "x" } });

  envy::tui::section_delete(h);
  CHECK_FALSE(envy::tui::section_has_content(h));

  // Second delete should be a no-op
  envy::tui::section_delete(h);
  CHECK_FALSE(envy::tui::section_has_content(h));
}

// ============================================================================
// section_commit tests
// ============================================================================

TEST_CASE_FIXTURE(captured_output, "section_commit lands the row above what follows") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_content(
      h,
      envy::tui::section_frame{ .label = "hash",
                                .content =
                                    envy::tui::static_text_data{ .text = "committed" } });
  envy::tui::section_commit(h);
  CHECK_FALSE(envy::tui::section_has_content(h));

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  envy::tui::info("after");
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 2);
  CHECK(messages[0].find("hash") != std::string::npos);
  CHECK(messages[0].find("committed") != std::string::npos);
  CHECK(messages[1] == "after\n");
}

TEST_CASE_FIXTURE(captured_output, "section_commit with nothing to say says nothing") {
  envy::tui::test::g_isatty = true;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_commit(h);  // retires the row anyway: nothing left to draw
  envy::tui::section_commit(h);  // already retired
  envy::tui::section_commit(envy::tui::kInvalidSection);
  envy::tui::section_commit(99999);

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  envy::tui::info("only line");
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 1);
  CHECK(messages[0] == "only line\n");
}

TEST_CASE_FIXTURE(captured_output, "section_commit commits one line per row") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;

  for (auto const *name : { "first", "second" }) {
    auto const h{ envy::tui::section_create() };
    envy::tui::section_set_content(
        h,
        envy::tui::section_frame{ .label = "hash",
                                  .content =
                                      envy::tui::static_text_data{ .text = name } });
    envy::tui::section_commit(h);
    CHECK_FALSE(envy::tui::section_has_content(h));
  }

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 2);
  CHECK(messages[0].find("first") != std::string::npos);
  CHECK(messages[1].find("second") != std::string::npos);
}

TEST_CASE_FIXTURE(captured_output, "section_commit off a TTY renders the fallback row") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_content(
      h,
      envy::tui::section_frame{ .label = "[extract]",
                                .content =
                                    envy::tui::static_text_data{ .text = "done" } });
  envy::tui::section_commit(h);

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 1);
  CHECK(messages[0] == "[extract] done\n");

  envy::tui::test::g_isatty = true;
}

TEST_CASE_FIXTURE(captured_output, "fallback renderer leaves an outcome row unpainted") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;
  envy::tui::section_frame const frame{ .label = "[pkg]",
                                        .content = envy::tui::static_text_data{
                                            .text = "installed" } };
  auto const painted{ [&](auto set) {
    messages.clear();
    set(envy::tui::section_create(), frame);
    envy::tui::run(std::nullopt);
    envy::tui::shutdown();
    envy::tui::sections_clear();
    return stream().find("installed") != std::string::npos;
  } };

  CHECK(painted(envy::tui::section_set_content));  // control: an ordinary row is painted
  CHECK_FALSE(painted(envy::tui::section_set_outcome));

  envy::tui::test::g_isatty = true;
}

TEST_CASE_FIXTURE(captured_output, "section_commit off a TTY withholds a complete row") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_outcome(  // the caller prints this row itself
      h,
      envy::tui::section_frame{ .label = "import",
                                .content =
                                    envy::tui::static_text_data{ .text = "imported" } });
  envy::tui::section_commit(h);

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  CHECK(messages.empty());

  envy::tui::test::g_isatty = true;
}

namespace {

// A bar's last frame, of the shape the vendor and extract phases publish.
envy::tui::section_frame last_frame(char const *label, char const *status) {
  return envy::tui::section_frame{ .label = label,
                                   .content = envy::tui::progress_data{ .percent = 100.0,
                                                                        .status = status },
                                   .terminal = true };
}

}  // namespace

TEST_CASE_FIXTURE(captured_output, "a terminal frame off a TTY lands without a commit") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;

  // The fallback renderer only samples on a timer, so a step that finishes between two
  // ticks would otherwise lose its last word entirely.
  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_content(h, last_frame("[vendor]", "vendored 12 files"));

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 1);
  CHECK(messages[0].find("vendored 12 files") != std::string::npos);
  CHECK(messages[0].find("[vendor]") != std::string::npos);

  envy::tui::section_delete(h);
  envy::tui::test::g_isatty = true;
}

TEST_CASE_FIXTURE(captured_output, "a mid-flight frame off a TTY says so once") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_content(
      h,
      envy::tui::section_frame{
          .label = "vendor",
          .content = envy::tui::progress_data{ .percent = 40.0, .status = "6 files" } });

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  // A row's first sample is due immediately -- the 2s throttle governs the ones after it,
  // so a step that never changes still announces itself. Plain text: off a TTY there is no
  // live region to paint into, and the line stands in the scrollback like a log line.
  auto const out{ stream() };
  CHECK(out == "vendor 6 files: 40.0%\n");

  envy::tui::section_delete(h);
  envy::tui::test::g_isatty = true;
}

TEST_CASE_FIXTURE(captured_output, "a terminal frame on a TTY stays in the live region") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_content(h, last_frame("vendor", "vendored 12 files"));

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  // Painted, not said: the row arrives wrapped in the live region's escapes -- hide the
  // cursor, clear to end of line -- and never as a bare line that would double it.
  auto const out{ stream() };
  CHECK(out.find("\x1b[?25l") != std::string::npos);
  CHECK(out.find("vendored 12 files\x1b[K") != std::string::npos);
  CHECK(out.find("vendored 12 files\n") == std::string::npos);

  envy::tui::section_delete(h);
}

TEST_CASE_FIXTURE(captured_output, "the same terminal frame twice is said once") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_content(h, last_frame("vendor", "vendored 12 files"));
  envy::tui::section_set_content(h, last_frame("vendor", "vendored 12 files"));
  envy::tui::section_set_content(h, last_frame("vendor", "kept: contents differ"));

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 2);
  CHECK(messages[0].find("vendored 12 files") != std::string::npos);
  CHECK(messages[1].find("kept: contents differ") != std::string::npos);

  envy::tui::section_delete(h);
  envy::tui::test::g_isatty = true;
}

TEST_CASE_FIXTURE(captured_output, "committing an already-said frame adds nothing") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_content(h, last_frame("vendor", "vendored 12 files"));
  envy::tui::section_commit(h);

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  REQUIRE(messages.size() == 1);
  CHECK(messages[0].find("vendored 12 files") != std::string::npos);

  envy::tui::test::g_isatty = true;
}

// ============================================================================
// DISPLAY (row display text) tests
// ============================================================================

TEST_CASE("display leads column two and never widens column one") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;
  envy::tui::test::g_now = std::chrono::steady_clock::now();

  envy::tui::section_frame const frame{
    .label = "[fi.github@r0]",
    .display = "libusb/hidapi",
    .content = envy::tui::progress_data{ .percent = 50.0, .status = "2MB" }
  };

  // A display string must not widen column one, or one named row indents every other.
  CHECK(envy::tui::measure_label_width(frame) ==
        std::string_view{ "[fi.github@r0]" }.size());

  std::string const output{ envy::tui::test::render_section_frame(frame) };
  CHECK(output.starts_with("[fi.github@r0] libusb/hidapi  50% ["));

  envy::tui::section_frame const done{ .label = "[fi.github@r0]",
                                       .display = "libusb/hidapi",
                                       .content = envy::tui::static_text_data{
                                           .text = "installed (1.2s)" } };
  CHECK(envy::tui::test::render_section_frame(done) ==
        "[fi.github@r0] libusb/hidapi installed (1.2s)\n");
}

TEST_CASE("display names the row, not each child under it") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;
  envy::tui::test::g_now = std::chrono::steady_clock::now();

  envy::tui::section_frame parent{
    .label = "[pkg]",
    .display = "some/repo",
    .content = envy::tui::progress_data{ .percent = 50.0, .status = "fetch" }
  };
  parent.children.push_back(envy::tui::section_frame{
      .label = "a.git",
      .content = envy::tui::progress_data{ .percent = 20.0, .status = "20%" } });
  parent.children.push_back(envy::tui::section_frame{
      .label = "b.git",
      .content = envy::tui::progress_data{ .percent = 80.0, .status = "80%" } });

  std::string const output{ envy::tui::test::render_section_frame(parent) };
  std::size_t occurrences{ 0 };
  for (std::size_t at{ output.find("some/repo") }; at != std::string::npos;
       at = output.find("some/repo", at + 1)) {
    ++occurrences;
  }
  CHECK(occurrences == 1);
}

TEST_CASE("fallback render puts display after the label, bracketing nothing twice") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;
  envy::tui::test::g_now = std::chrono::steady_clock::now();

  envy::tui::section_frame const frame{ .label = "[pkg@v1]",
                                        .display = "libusb/hidapi",
                                        .content = envy::tui::static_text_data{
                                            .text = "cache hit" } };
  CHECK(envy::tui::test::render_section_frame(frame) ==
        "[pkg@v1] libusb/hidapi cache hit\n");
  envy::tui::test::g_isatty = true;
}

TEST_CASE_FIXTURE(captured_output, "section_set_display stamps every later frame") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;

  auto const h{ envy::tui::section_create() };
  envy::tui::section_set_display(h, "libusb/hidapi");  // set once, when the spec loads
  envy::tui::section_set_content(
      h,
      envy::tui::section_frame{ .label = "[fi.github@r0]",
                                .content =
                                    envy::tui::static_text_data{ .text = "installed" } });
  envy::tui::section_commit(h);

  CHECK_NOTHROW(envy::tui::run(std::nullopt));
  CHECK_NOTHROW(envy::tui::shutdown());

  // max_label_width is process-wide, so match the columns, not the padding between them.
  auto const line{ std::ranges::find_if(messages, [](std::string const &message) {
    return message.starts_with("[fi.github@r0]");
  }) };
  REQUIRE(line != messages.end());
  CHECK(line->find("libusb/hidapi installed") != std::string::npos);
}

TEST_CASE("the display column pads, so every row's status starts in one place") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;
  envy::tui::test::g_now = std::chrono::steady_clock::now();

  auto const row{ [](char const *label, char const *display) {
    return envy::tui::section_frame{ .label = label,
                                     .display = display,
                                     .content = envy::tui::static_text_data{
                                         .text = "installed" } };
  } };

  // The widest of each column, as the renderer accumulates them across live rows.
  std::size_t const labels{ std::string_view{ "[fi.arm-none-eabi-gcc@r4]" }.size() };
  std::size_t const displays{ std::string_view{ "cesanta/mongoose" }.size() };

  std::string const widest{ envy::tui::test::render_section_frame(
      row("[fi.github@r0]", "cesanta/mongoose"),
      labels,
      displays) };
  std::string const shorter{ envy::tui::test::render_section_frame(
      row("[fi.arm-none-eabi-gcc@r4]", "13.2.rel1"),
      labels,
      displays) };
  std::string const none{
    envy::tui::test::render_section_frame(row("[fi.nanoprintf@r1]", ""), labels, displays)
  };

  CHECK(widest.find("installed") == shorter.find("installed"));
  CHECK(shorter.find("installed") == none.find("installed"));
}

TEST_CASE("no spec set a display, so the row carries no display column") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;

  envy::tui::section_frame const frame{ .label = "[pkg]",
                                        .content = envy::tui::static_text_data{
                                            .text = "installed" } };
  CHECK(envy::tui::test::render_section_frame(frame, 5, 0) == "[pkg] installed\n");
}

TEST_CASE_FIXTURE(captured_output, "a shrinking live region leaves no blank line below") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;

  auto const row{ [](char const *label, char const *text) {
    return envy::tui::section_frame{ .label = label,
                                     .content =
                                         envy::tui::static_text_data{ .text = text } };
  } };
  auto tall{ row("[pkg]", "2/3 submodules") };
  tall.children = { row("a", "fetching"), row("b", "fetching") };

  REQUIRE(envy::tui::test::paint_live_region({ tall }, 0) == 3);
  messages.clear();

  // Back to the top, one row, the stale two cleared from the end of it: the cursor parks
  // on the row, as after any paint, so shutdown's newline leaves no gap behind it.
  CHECK(envy::tui::test::paint_live_region({ row("[pkg]", "installed") }, 3) == 1);
  CHECK(stream().find('\n') == std::string::npos);
  CHECK(stream().find("\x1b[0J") != std::string::npos);
}

TEST_CASE_FIXTURE(captured_output, "a live region never outgrows the terminal") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = true;
  envy::tui::test::g_terminal_height = 4;

  std::vector<envy::tui::section_frame> rows;
  for (int i{ 0 }; i < 6; ++i) {
    rows.push_back({ .label = "[p" + std::to_string(i) + "]",
                     .content = envy::tui::static_text_data{ .text = "busy" } });
  }

  CHECK(envy::tui::test::paint_live_region(rows, 0) == 4);
  CHECK(stream().find("[p2]") != std::string::npos);
  CHECK(stream().find("[p3]") == std::string::npos);
  CHECK(stream().find("... 3 more") != std::string::npos);

  messages.clear();
  CHECK(envy::tui::test::paint_live_region({ rows.begin(), rows.begin() + 4 }, 4) == 4);
  CHECK(stream().find("more") == std::string::npos);  // exactly a screenful fits

  messages.clear();
  CHECK(envy::tui::test::paint_live_region(rows, 4, true) == 6);  // nothing repaints it
  CHECK(stream().find("[p5]") != std::string::npos);
  envy::tui::test::g_terminal_height = 0;
}

TEST_CASE("a child's children indent one level further, at any depth") {
  envy::tui::test::g_terminal_width = 120;
  envy::tui::test::g_isatty = false;
  envy::tui::test::g_now = std::chrono::steady_clock::now();

  auto const row{ [](char const *label) {
    return envy::tui::section_frame{ .label = label,
                                     .content =
                                         envy::tui::static_text_data{ .text = "x" } };
  } };
  auto leaf_parent{ row("lib") };
  leaf_parent.children.push_back(row("leaf"));
  auto fetch{ row("super.git") };
  fetch.children.push_back(std::move(leaf_parent));
  auto pkg{ row("[pkg]") };
  pkg.children.push_back(std::move(fetch));

  CHECK(envy::tui::test::render_section_frame(pkg) ==
        "[pkg] x\n  super.git x\n    lib x\n      leaf x\n");
  envy::tui::test::g_isatty = true;
}

TEST_CASE("fetch_git_tree_frame: X/Y over the tree, a child row per repo in flight") {
  envy::fetch_git_tree_progress const prog{
    .done = 9,
    .total = 24,
    .received_bytes = 3 * 1024 * 1024,
    .in_flight = { { .path = "components/bt/lib",
                     .counters = { .total_objects = 400,
                                   .received_objects = 100,
                                   .received_bytes = 2048 } },
                   { .path = "components/heap/tlsf" },
                   { .path = "components/lwip/lwip",
                     .counters = { .total_objects = 10,
                                   .received_objects = 10,
                                   .total_deltas = 8,
                                   .indexed_deltas = 2 } },
                   { .path = "components/spiffs/spiffs",
                     .retry =
                         envy::fetch_retry_progress{ .attempt = 2,
                                                     .remaining =
                                                         std::chrono::milliseconds{ 5500 },
                                                     .reason = "transfer" } } }
  };

  auto const frame{ envy::tui_actions::fetch_git_tree_frame("[pkg]", prog, "idf.git") };
  CHECK(frame.label == "[pkg]");
  auto const &bar{ std::get<envy::tui::progress_data>(frame.content) };
  CHECK(bar.percent == doctest::Approx(37.5));
  CHECK(bar.status == "9/24 submodules 3.00MB idf.git");

  REQUIRE(frame.children.size() == 4);
  CHECK(frame.children[0].label == "components/bt/lib");
  auto const &receiving{ std::get<envy::tui::progress_data>(frame.children[0].content) };
  CHECK(receiving.percent == doctest::Approx(25.0));
  CHECK(receiving.status == "100/400 objects 2.00KB");

  CHECK(std::get<envy::tui::spinner_data>(frame.children[1].content).text ==
        "starting...");

  auto const &resolving{ std::get<envy::tui::progress_data>(frame.children[2].content) };
  CHECK(resolving.percent == doctest::Approx(25.0));
  CHECK(resolving.status == "2/8 deltas");

  CHECK(std::get<envy::tui::spinner_data>(frame.children[3].content).text ==
        "retry 2 in 6s (transfer)");
}

TEST_CASE("a git row names the checkout once the pack is in, and counts its files") {
  envy::fetch_git_tree_progress const prog{
    .done = 0,
    .total = 1,
    .in_flight = { { .path = "components/lwip/lwip",
                     .counters = { .total_objects = 10,
                                   .received_objects = 10,
                                   .total_deltas = 8,
                                   .indexed_deltas = 8,
                                   .checkout_done = 450,
                                   .checkout_total = 1800 } } }
  };
  auto const frame{ envy::tui_actions::fetch_git_tree_frame("[pkg]", prog, {}) };
  REQUIRE(frame.children.size() == 1);
  auto const &checkout{ std::get<envy::tui::progress_data>(frame.children[0].content) };
  CHECK(checkout.percent == doctest::Approx(25.0));
  CHECK(checkout.status == "checkout 450/1800 files");
}

TEST_CASE("fetch_git_tree_frame: nothing found yet is an empty bar, not a division") {
  auto const frame{
    envy::tui_actions::fetch_git_tree_frame("[pkg]", envy::fetch_git_tree_progress{}, {})
  };
  CHECK(std::get<envy::tui::progress_data>(frame.content).percent == 0.0);
  CHECK(std::get<envy::tui::progress_data>(frame.content).status == "0/0 submodules");
  CHECK(frame.children.empty());
}

TEST_CASE("archive_progress_frame: stated totals count against them, the bar on bytes") {
  // Files and bytes at different ratios: one large file must not pin the bar at its count.
  envy::extract_progress const prog{ .bytes_processed = 2048,
                                     .files_processed = 3,
                                     .input_bytes_processed = 10,
                                     .input_bytes_total = 100,
                                     .totals = envy::extract_totals{ .files = 12,
                                                                     .bytes = 4096 } };
  auto const frame{
    envy::tui_actions::archive_progress_frame("[pkg]", prog, "sdk.tar.zst", false)
  };
  CHECK(frame.label == "[pkg]");
  auto const &bar{ std::get<envy::tui::progress_data>(frame.content) };
  CHECK(bar.percent == doctest::Approx(50.0));
  CHECK(bar.status == "3/12 files 2.00KB/4.00KB sdk.tar.zst");
  CHECK_FALSE(frame.terminal);
}

TEST_CASE("archive_progress_frame: stated totals with no bytes put the bar on files") {
  envy::extract_progress const prog{ .files_processed = 1,
                                     .totals =
                                         envy::extract_totals{ .files = 4, .bytes = 0 } };
  auto const frame{ envy::tui_actions::archive_progress_frame("[pkg]", prog, {}, false) };
  auto const &bar{ std::get<envy::tui::progress_data>(frame.content) };
  CHECK(bar.percent == doctest::Approx(25.0));
  CHECK(bar.status == "1/4 files 0B/0B");
}

TEST_CASE(
    "archive_progress_frame: unstated totals count files over the archive bytes read") {
  envy::extract_progress const prog{ .bytes_processed = 999,
                                     .files_processed = 7,
                                     .input_bytes_processed = 300,
                                     .input_bytes_total = 1200 };
  auto const frame{
    envy::tui_actions::archive_progress_frame("[pkg]", prog, "sdk.tar.xz", false)
  };
  auto const &bar{ std::get<envy::tui::progress_data>(frame.content) };
  CHECK(bar.percent == doctest::Approx(25.0));
  CHECK(bar.status == "7 files sdk.tar.xz");
}

TEST_CASE(
    "archive_progress_frame: terminal is a full bar; nothing known divides nothing") {
  auto const done{ envy::tui_actions::archive_progress_frame(
      "[pkg]",
      { .files_processed = 2, .input_bytes_processed = 1, .input_bytes_total = 9 },
      {},
      true) };
  CHECK(std::get<envy::tui::progress_data>(done.content).percent == 100.0);
  CHECK(std::get<envy::tui::progress_data>(done.content).status == "2 files");
  CHECK(done.terminal);

  auto const empty{ envy::tui_actions::archive_progress_frame("[pkg]", {}, {}, false) };
  CHECK(std::get<envy::tui::progress_data>(empty.content).percent == 0.0);
  CHECK(std::get<envy::tui::progress_data>(empty.content).status == "0 files");
}

TEST_CASE(
    "extract_progress_tracker: a set's row sums finished items and the one in flight") {
  envy::tui_actions::extract_progress_tracker t{ envy::tui::kInvalidSection,
                                                 "pkg",
                                                 { "sdk.tar.xz", "notes.txt" },
                                                 1000,
                                                 std::nullopt };
  auto const child_text{ [](envy::tui::section_frame const &child) -> std::string {
    if (auto const *t{ std::get_if<envy::tui::static_text_data>(&child.content) }) {
      return t->text;
    }
    if (auto const *s{ std::get_if<envy::tui::spinner_data>(&child.content) }) {
      return s->text;
    }
    return {};
  } };

  t.begin(0);
  t({ .bytes_processed = 50, .files_processed = 3, .input_bytes_processed = 200 });
  auto const first{ t.frame(false) };
  CHECK(first.label == "[pkg]");
  CHECK(std::get<envy::tui::progress_data>(first.content).percent ==
        doctest::Approx(20.0));
  CHECK(std::get<envy::tui::progress_data>(first.content).status == "3 files");
  REQUIRE(first.children.size() == 2);
  CHECK(child_text(first.children[0]) == "extracting");
  CHECK(child_text(first.children[1]) == "pending");

  // The archive's last read trails its size; the item ends having consumed all of it.
  t({ .bytes_processed = 90, .files_processed = 4, .input_bytes_processed = 590 });
  t.end(600);
  t.begin(1);
  t({ .bytes_processed = 11, .files_processed = 1, .input_bytes_processed = 100 });
  auto const second{ t.frame(false) };
  CHECK(std::get<envy::tui::progress_data>(second.content).percent ==
        doctest::Approx(70.0));
  CHECK(std::get<envy::tui::progress_data>(second.content).status == "5 files");
  CHECK(child_text(second.children[0]) == "done");
  CHECK(child_text(second.children[1]) == "extracting");

  t.end(400);
  auto const last{ t.frame(true) };
  CHECK(std::get<envy::tui::progress_data>(last.content).percent == 100.0);
  CHECK(std::get<envy::tui::progress_data>(last.content).status == "5 files");
  CHECK(last.terminal);
}

TEST_CASE("extract_progress_tracker: stated totals land the finished row on them") {
  envy::tui_actions::extract_progress_tracker t{ envy::tui::kInvalidSection,
                                                 "pkg",
                                                 { "sdk.zip" },
                                                 500,
                                                 envy::extract_totals{ .files = 10,
                                                                       .bytes = 4096 } };
  t({ .bytes_processed = 1024, .files_processed = 5, .input_bytes_processed = 250 });

  auto const mid{ t.frame(false) };
  CHECK(std::get<envy::tui::progress_data>(mid.content).percent == doctest::Approx(25.0));
  CHECK(std::get<envy::tui::progress_data>(mid.content).status ==
        "5/10 files 1.00KB/4.00KB sdk.zip");
  CHECK(mid.children.empty());

  CHECK(std::get<envy::tui::progress_data>(t.frame(true).content).status ==
        "10/10 files 4.00KB/4.00KB sdk.zip");
}

#endif  // ENVY_UNIT_TEST

TEST_CASE("fetch_all_progress_tracker: race - one slot reported from several threads") {
  // S3 reports one slot from several SDK threads. A label read aliasing the slot's frame
  // crashes here while another thread rewrites it.
  constexpr int kThreads{ 4 };
  constexpr int kRounds{ 200 };  // threads collide most just after a gate opens
  constexpr int kUpdates{ 50 };
  envy::tui_actions::fetch_all_progress_tracker tracker{
    envy::tui::kInvalidSection,
    "local.tracker@v1",
    { "an-archive-name-too-long-for-the-small-string-buffer.tar.gz" },
    "fetching"
  };
  auto const cb{ tracker.make_callback(0) };

  for (int round{ 0 }; round < kRounds; ++round) {
    std::atomic_int gate{ 0 };
    std::vector<std::thread> threads;
    for (int i{ 0 }; i < kThreads; ++i) {
      threads.emplace_back([&] {
        ++gate;
        while (gate < kThreads) { std::this_thread::yield(); }
        for (int n{ 0 }; n < kUpdates; ++n) {
          cb(envy::fetch_transfer_progress{ .transferred = static_cast<std::uint64_t>(n),
                                            .total = kUpdates });
        }
      });
    }
    for (auto &t : threads) { t.join(); }
  }
  tracker.finish();
}

TEST_CASE("release_text: the wait so far, then who holds the file when known") {
  CHECK(envy::tui_actions::release_text(
            { .elapsed = std::chrono::milliseconds{ 3400 } }) == "awaiting release 3s");
  CHECK(envy::tui_actions::release_text({ .elapsed = std::chrono::milliseconds{ 12000 },
                                          .holders = "MsMpEng.exe (pid 4321)" }) ==
        "awaiting release 12s from MsMpEng.exe (pid 4321)");
}
