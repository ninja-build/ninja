// Copyright 2016 Google Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "status_printer.h"

#ifdef _WIN32
#include "win32port.h"
#else
#ifndef __STDC_FORMAT_MACROS
#define __STDC_FORMAT_MACROS
#endif
#include <cinttypes>
#endif

#include <stdarg.h>
#include <stdlib.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#include <algorithm>

#include "build.h"
#include "debug_flags.h"
#include "elide_middle.h"
#include "exit_status.h"
#include "lexer.h"
#include "metrics.h"
#include "util.h"

using namespace std;

namespace {
/// Env that resolves variables in a `--status` format string by asking
/// the StatusPrinter for their current value. `$description` is handled
/// here because its value is per-edge state passed in at print time.
struct StatusFormatEnv : public Env {
  const StatusPrinter* printer;
  const string& description;
  StatusFormatEnv(const StatusPrinter* p, const string& d)
      : printer(p), description(d) {}
  string LookupVariable(StringPiece var) override {
    if (var == "description")
      return description;
    return printer->FormatStatusVariable(var);
  }
};

/// Delay between two redraws of the multi-line status. Elapsed times are
/// shown in tenths of a second, so nothing is gained by going faster.
const int64_t kMultiLineRefreshMillis = 100;

/// Shorter delay used to show that an edge finished. Not zero: writing to the
/// console is slow, particularly on Windows, and redrawing for each edge
/// would make it the bottleneck of a build with many short edges.
const int64_t kMultiLineUpdateMillis = 50;

/// Width of the multi-line status when the terminal width is unknown.
const size_t kMultiLineDefaultColumns = 80;

/// The multi-line status does not have more lines than this.
const size_t kMultiLineMaxEdges = 9;
}  // namespace

Status* Status::factory(const BuildConfig& config) {
  return new StatusPrinter(config);
}

StatusPrinter::StatusPrinter(const BuildConfig& config)
    : config_(config), started_edges_(0), finished_edges_(0), total_edges_(0),
      running_edges_(0), progress_status_format_(NULL),
      current_rate_(config.parallelism) {
  // Don't do anything fancy in verbose mode.
  if (config_.verbosity != BuildConfig::NORMAL)
    printer_.set_smart_terminal(false);

  if (config_.multiline_console && config_.verbosity == BuildConfig::NORMAL &&
      printer_.supports_cursor_movement()) {
    multi_line_status_ = true;
    UpdateTerminalSize();
  }

  if (config.progress_status_format) {
    // --status uses Ninja-style variable expansion ($var / ${var}).
    // Append a newline because Lexer::ReadVarValue terminates on \n.
    string input = string(config.progress_status_format) + "\n";
    Lexer lexer;
    lexer.Start("--status", input);
    status_eval_.reset(new EvalString());
    string err;
    if (!lexer.ReadVarValue(status_eval_.get(), &err))
      Fatal("invalid --status: %s", err.c_str());
    progress_status_format_ = NULL;
  } else {
    progress_status_format_ = getenv("NINJA_STATUS");
    if (!progress_status_format_)
      progress_status_format_ = "[%f/%t] ";
  }
}

void StatusPrinter::EdgeAddedToPlan(const Edge* edge) {
  ++total_edges_;

  // Do we know how long did this edge take last time?
  if (edge->prev_elapsed_time_millis != -1) {
    ++eta_predictable_edges_total_;
    ++eta_predictable_edges_remaining_;
    eta_predictable_cpu_time_total_millis_ += edge->prev_elapsed_time_millis;
    eta_predictable_cpu_time_remaining_millis_ +=
        edge->prev_elapsed_time_millis;
  } else
    ++eta_unpredictable_edges_remaining_;
}

void StatusPrinter::EdgeRemovedFromPlan(const Edge* edge) {
  --total_edges_;

  // Do we know how long did this edge take last time?
  if (edge->prev_elapsed_time_millis != -1) {
    --eta_predictable_edges_total_;
    --eta_predictable_edges_remaining_;
    eta_predictable_cpu_time_total_millis_ -= edge->prev_elapsed_time_millis;
    eta_predictable_cpu_time_remaining_millis_ -=
        edge->prev_elapsed_time_millis;
  } else
    --eta_unpredictable_edges_remaining_;
}

void StatusPrinter::BuildEdgeStarted(const Edge* edge,
                                     int64_t start_time_millis) {
  ++started_edges_;
  ++running_edges_;
  time_millis_ = start_time_millis;

  if (multi_line_status_)
    MultiLineEdgeStarted(edge);
  else if (edge->use_console() || printer_.is_smart_terminal())
    PrintStatus(edge, start_time_millis);

  if (edge->use_console())
    printer_.SetConsoleLocked(true);
}

void StatusPrinter::RecalculateProgressPrediction() {
  time_predicted_percentage_ = 0.0;

  // Sometimes, the previous and actual times may be wildly different.
  // For example, the previous build may have been fully recovered from ccache,
  // so it was blazing fast, while the new build no longer gets hits from ccache
  // for whatever reason, so it actually compiles code, which takes much longer.
  // We should detect such cases, and avoid using "wrong" previous times.

  // Note that we will only use the previous times if there are edges with
  // previous time knowledge remaining.
  bool use_previous_times = eta_predictable_edges_remaining_ &&
                            eta_predictable_cpu_time_remaining_millis_;

  // Iff we have sufficient statistical information for the current run,
  // that is, if we have took at least 15 sec AND finished at least 5% of edges,
  // we can check whether our performance so far matches the previous one.
  if (use_previous_times && total_edges_ && finished_edges_ &&
      (time_millis_ >= 15 * 1e3) &&
      (((double)finished_edges_ / total_edges_) >= 0.05)) {
    // Over the edges we've just run, how long did they take on average?
    double actual_average_cpu_time_millis =
        (double)cpu_time_millis_ / finished_edges_;
    // What is the previous average, for the edges with such knowledge?
    double previous_average_cpu_time_millis =
        (double)eta_predictable_cpu_time_total_millis_ /
        eta_predictable_edges_total_;

    double ratio = std::max(previous_average_cpu_time_millis,
                            actual_average_cpu_time_millis) /
                   std::min(previous_average_cpu_time_millis,
                            actual_average_cpu_time_millis);

    // Let's say that the average times should differ by less than 10x
    use_previous_times = ratio < 10;
  }

  int edges_with_known_runtime = finished_edges_;
  if (use_previous_times)
    edges_with_known_runtime += eta_predictable_edges_remaining_;
  if (edges_with_known_runtime == 0)
    return;

  int edges_with_unknown_runtime = use_previous_times
                                       ? eta_unpredictable_edges_remaining_
                                       : (total_edges_ - finished_edges_);

  // Given the time elapsed on the edges we've just run,
  // and the runtime of the edges for which we know previous runtime,
  // what's the edge's average runtime?
  int64_t edges_known_runtime_total_millis = cpu_time_millis_;
  if (use_previous_times)
    edges_known_runtime_total_millis +=
        eta_predictable_cpu_time_remaining_millis_;

  double average_cpu_time_millis =
      (double)edges_known_runtime_total_millis / edges_with_known_runtime;

  // For the edges for which we do not have the previous runtime,
  // let's assume that their average runtime is the same as for the other edges,
  // and we therefore can predict their remaining runtime.
  double unpredictable_cpu_time_remaining_millis =
      average_cpu_time_millis * edges_with_unknown_runtime;

  // And therefore we can predict the remaining and total runtimes.
  double total_cpu_time_remaining_millis =
      unpredictable_cpu_time_remaining_millis;
  if (use_previous_times)
    total_cpu_time_remaining_millis +=
        eta_predictable_cpu_time_remaining_millis_;
  double total_cpu_time_millis =
      cpu_time_millis_ + total_cpu_time_remaining_millis;
  if (total_cpu_time_millis == 0.0)
    return;

  // After that we can tell how much work we've completed, in time units.
  time_predicted_percentage_ = cpu_time_millis_ / total_cpu_time_millis;
}

void StatusPrinter::BuildEdgeFinished(Edge* edge, int64_t start_time_millis,
                                      int64_t end_time_millis, ExitStatus exit_code,
                                      const string& output) {
  time_millis_ = end_time_millis;
  ++finished_edges_;

  int64_t elapsed = end_time_millis - start_time_millis;
  cpu_time_millis_ += elapsed;

  // Do we know how long did this edge take last time?
  if (edge->prev_elapsed_time_millis != -1) {
    --eta_predictable_edges_remaining_;
    eta_predictable_cpu_time_remaining_millis_ -=
        edge->prev_elapsed_time_millis;
  } else
    --eta_unpredictable_edges_remaining_;

  if (edge->use_console())
    printer_.SetConsoleLocked(false);

  if (config_.verbosity == BuildConfig::QUIET)
    return;

  if (multi_line_status_) {
    MultiLineEdgeFinished(edge, exit_code != ExitSuccess || !output.empty());
  } else if (!edge->use_console()) {
    PrintStatus(edge, end_time_millis);
  }

  --running_edges_;

  // Print the command that is spewing before printing its output.
  if (exit_code != ExitSuccess) {
    string outputs;
    for (vector<Node*>::const_iterator o = edge->outputs_.begin();
         o != edge->outputs_.end(); ++o)
      outputs += (*o)->path() + " ";

    string failed = "FAILED: [code=" + std::to_string(exit_code) + "] ";
    if (printer_.supports_color()) {
        printer_.PrintOnNewLine("\x1B[31m" + failed + "\x1B[0m" + outputs + "\n");
    } else {
        printer_.PrintOnNewLine(failed + outputs + "\n");
    }
    printer_.PrintOnNewLine(edge->EvaluateCommand() + "\n");
  }

  if (!output.empty()) {
#ifdef _WIN32
    // Fix extra CR being added on Windows, writing out CR CR LF (#773)
    fflush(stdout);  // Begin Windows extra CR fix
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    // ninja sets stdout and stderr of subprocesses to a pipe, to be able to
    // check if the output is empty. Some compilers, e.g. clang, check
    // isatty(stderr) to decide if they should print colored output.
    // To make it possible to use colored output with ninja, subprocesses should
    // be run with a flag that forces them to always print color escape codes.
    // To make sure these escape codes don't show up in a file if ninja's output
    // is piped to a file, ninja strips ansi escape codes again if it's not
    // writing to a |smart_terminal_|.
    // (Launching subprocesses in pseudo ttys doesn't work because there are
    // only a few hundred available on some systems, and ninja can launch
    // thousands of parallel compile commands.)
    if (printer_.supports_color() || output.find('\x1b') == std::string::npos) {
      printer_.PrintOnNewLine(output);
    } else {
      std::string final_output = StripAnsiEscapeCodes(output);
      printer_.PrintOnNewLine(final_output);
    }

#ifdef _WIN32
    fflush(stdout);
    _setmode(_fileno(stdout), _O_TEXT);  // End Windows extra CR fix
#endif
  }
}

void StatusPrinter::BuildStarted() {
  started_edges_ = 0;
  finished_edges_ = 0;
  running_edges_ = 0;
}

void StatusPrinter::BuildFinished() {
  printer_.SetConsoleLocked(false);
  if (multi_line_status_) {
    // Edges are still running here when the build got interrupted.
    running_.clear();
    // Replace the block by the regular status of the last finished edge, as
    // left on screen in single-line mode.
    string status;
    if (!last_finished_.empty()) {
      status = FormatStatus(last_finished_, time_millis_);
      ElideMiddleInPlace(status, MultiLineColumns());
      status += "\n";
      last_finished_.clear();
    }
    ReplaceBlock(status);
  }
  printer_.PrintOnNewLine("");
}

int StatusPrinter::Report() {
  // A console job owns the terminal: do not draw over its output.
  if (!multi_line_status_ || printer_.is_console_locked())
    return -1;

  // This is not done when an edge finishes, but here, once the edges
  // replacing it are started: the block would lose its last line and get it
  // back a moment later.
  int64_t delay = kMultiLineRefreshMillis;
  if (block_lines_ == 0)
    delay = 0;  // Output was printed over the block.
  else if (edge_finished_)
    delay = kMultiLineUpdateMillis;

  const int64_t elapsed = GetTimeMillis() - last_draw_millis_;
  if (elapsed < delay)
    return static_cast<int>(delay - elapsed);
  DrawFrame();
  return kMultiLineRefreshMillis;
}

void StatusPrinter::MultiLineEdgeStarted(const Edge* edge) {
  if (explanations_) {
    // Explanations are regular output, they cannot go inside the block.
    ReplaceBlock("");
    explanations_->ExplainEdge(edge);
  }

  RunningEdge running = { edge, started_edges_, GetTimeMillis(),
                          edge->GetBinding("description") };
  if (running.description.empty())
    running.description = edge->GetBinding("command");

  if (edge->use_console()) {
    // The job is about to own the terminal: print its status for good, as in
    // single-line mode.
    last_finished_.clear();
    ReplaceBlock(FormatStatus(running.description, time_millis_) + "\n");
  } else {
    running_.push_back(running);
  }
}

void StatusPrinter::MultiLineEdgeFinished(const Edge* edge, bool has_output) {
  vector<RunningEdge>::iterator running = running_.begin();
  while (running != running_.end() && running->edge != edge)
    ++running;
  // The status of a console edge was printed when it started.
  if (running == running_.end())
    return;

  last_finished_.clear();
  if (has_output) {
    // The output follows the regular status of its edge, which tells the
    // progress of the build. The next frame draws the block below it.
    string status = FormatStatus(running->description, time_millis_);
    ElideMiddleInPlace(status, MultiLineColumns());
    ReplaceBlock(status + "\n");
  } else {
    last_finished_ = running->description;
  }
  running_.erase(running);
  edge_finished_ = true;
}

string StatusPrinter::MultiLineStatus(const RunningEdge& running,
                                      int64_t elapsed_millis,
                                      size_t width) const {
  char prefix[32];
  snprintf(prefix, sizeof(prefix), "[%d/%d] ", running.sequence, total_edges_);
  string text = prefix + running.description;

  char elapsed[32];
  const int tenths = static_cast<int>(elapsed_millis / 100);
  snprintf(elapsed, sizeof(elapsed), " %d.%ds", tenths / 10, tenths % 10);

  const size_t columns = MultiLineColumns();
  ElideMiddleInPlace(text, columns - min(columns, strlen(elapsed)));
  // Align the elapsed times on the right with dots.
  const size_t size = text.size() + strlen(elapsed);
  if (size < width)
    text.append(width - size, '.');
  return text + elapsed;
}

size_t StatusPrinter::MultiLineColumns() const {
  // Do not write in the last column, so that lines never wrap.
  return (term_cols_ > 0 ? term_cols_ : kMultiLineDefaultColumns) - 1;
}

void StatusPrinter::UpdateTerminalSize() {
  size_t rows = 0;
  term_cols_ = 0;
#ifdef _WIN32
  CONSOLE_SCREEN_BUFFER_INFO csbi;
  if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
    rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    term_cols_ = csbi.srWindow.Right - csbi.srWindow.Left + 1;
  }
#else
  winsize size;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0) {
    rows = size.ws_row;
    term_cols_ = size.ws_col;
  }
#endif
  // The block must fit on screen to be overwritten: leave a row for the
  // cursor.
  max_running_lines_ = kMultiLineMaxEdges;
  if (rows > 0)
    max_running_lines_ = min(max(rows, size_t(2)) - 1, kMultiLineMaxEdges);
}

void StatusPrinter::ReplaceBlock(const string& text) {
  if (printer_.is_console_locked()) {
    // The block is not on screen, and output is buffered.
    if (!text.empty())
      printer_.PrintOnNewLine(text);
    return;
  }

  string out;
  if (block_lines_ > 0) {
    out = "\x1B[" + std::to_string(block_lines_) + "A\x1B[J";
    block_lines_ = 0;
  } else if (text.empty()) {
    return;
  } else {
    printer_.PrintOnNewLine("");
  }
  out += text;
  fwrite(out.data(), 1, out.size(), stdout);
  fflush(stdout);
}

void StatusPrinter::DrawFrame() {
  UpdateTerminalSize();

  // The whole frame goes out in one write: each one is a round trip to the
  // console.
  string frame;
  if (block_lines_ > 0)
    frame = "\x1B[" + std::to_string(block_lines_) + "A";
  else
    printer_.PrintOnNewLine("");

  int lines = 0;
  // Use the last line for the edges that do not fit, unless there is only
  // one of them.
  size_t shown = running_.size();
  if (shown > max_running_lines_)
    shown = max_running_lines_ - 1;
  const int64_t now = GetTimeMillis();
  // The block is as wide as its longest line so far: it does not shrink, so
  // that the elapsed times do not move around.
  size_t width = min(block_width_, MultiLineColumns());
  for (size_t i = 0; i < shown; ++i) {
    width = max(width, MultiLineStatus(running_[i],
                                       now - running_[i].start_time_millis, 0)
                           .size());
  }
  for (size_t i = 0; i < shown; ++i) {
    frame += MultiLineStatus(running_[i], now - running_[i].start_time_millis,
                             width) +
             "\x1B[K\n";
    ++lines;
  }
  if (shown < running_.size()) {
    frame += "  ... and " + std::to_string(running_.size() - shown) +
             " more\x1B[K\n";
    ++lines;
  }

  // Lines are overwritten in place to avoid flicker, so only what is left of
  // a taller block needs to be cleared.
  if (lines < block_lines_)
    frame += "\x1B[J";

  if (!frame.empty()) {
    fwrite(frame.data(), 1, frame.size(), stdout);
    fflush(stdout);
  }
  block_lines_ = lines;
  block_width_ = width;
  last_draw_millis_ = now;
  edge_finished_ = false;
}

string StatusPrinter::FormatProgressStatus(const char* progress_status_format,
                                           int64_t time_millis) const {
  string out;
  char buf[32];
  for (const char* s = progress_status_format; *s != '\0'; ++s) {
    if (*s == '%') {
      ++s;
      switch (*s) {
      case '%':
        out.push_back('%');
        break;

        // Started edges.
      case 's':
        snprintf(buf, sizeof(buf), "%d", started_edges_);
        out += buf;
        break;

        // Total edges.
      case 't':
        snprintf(buf, sizeof(buf), "%d", total_edges_);
        out += buf;
        break;

        // Running edges.
      case 'r': {
        snprintf(buf, sizeof(buf), "%d", running_edges_);
        out += buf;
        break;
      }

        // Unstarted edges.
      case 'u':
        snprintf(buf, sizeof(buf), "%d", total_edges_ - started_edges_);
        out += buf;
        break;

        // Finished edges.
      case 'f':
        snprintf(buf, sizeof(buf), "%d", finished_edges_);
        out += buf;
        break;

        // Overall finished edges per second.
      case 'o':
        SnprintfRate(finished_edges_ / (time_millis_ / 1e3), buf, "%.1f");
        out += buf;
        break;

        // Current rate, average over the last '-j' jobs.
      case 'c':
        current_rate_.UpdateRate(finished_edges_, time_millis_);
        SnprintfRate(current_rate_.rate(), buf, "%.1f");
        out += buf;
        break;

        // Percentage of edges completed
      case 'p': {
        int percent = 0;
        if (finished_edges_ != 0 && total_edges_ != 0)
          percent = (100 * finished_edges_) / total_edges_;
        snprintf(buf, sizeof(buf), "%3i%%", percent);
        out += buf;
        break;
      }

#define FORMAT_TIME_HMMSS(t)                                                \
  "%" PRId64 ":%02" PRId64 ":%02" PRId64 "", (t) / 3600, ((t) % 3600) / 60, \
      (t) % 60
#define FORMAT_TIME_MMSS(t) "%02" PRId64 ":%02" PRId64 "", (t) / 60, (t) % 60

        // Wall time
      case 'e':  // elapsed, seconds
      case 'w':  // elapsed, human-readable
      case 'E':  // ETA, seconds
      case 'W':  // ETA, human-readable
      {
        double elapsed_sec = time_millis_ / 1e3;
        double eta_sec = -1;  // To be printed as "?".
        if (time_predicted_percentage_ != 0.0) {
          // So, we know that we've spent time_millis_ wall clock,
          // and that is time_predicted_percentage_ percent.
          // How much time will we need to complete 100%?
          double total_wall_time = time_millis_ / time_predicted_percentage_;
          // Naturally, that gives us the time remaining.
          eta_sec = (total_wall_time - time_millis_) / 1e3;
        }

        const bool print_with_hours =
            elapsed_sec >= 60 * 60 || eta_sec >= 60 * 60;

        double sec = -1;
        switch (*s) {
        case 'e':  // elapsed, seconds
        case 'w':  // elapsed, human-readable
          sec = elapsed_sec;
          break;
        case 'E':  // ETA, seconds
        case 'W':  // ETA, human-readable
          sec = eta_sec;
          break;
        }

        if (sec < 0)
          snprintf(buf, sizeof(buf), "?");
        else {
          switch (*s) {
          case 'e':  // elapsed, seconds
          case 'E':  // ETA, seconds
            snprintf(buf, sizeof(buf), "%.3f", sec);
            break;
          case 'w':  // elapsed, human-readable
          case 'W':  // ETA, human-readable
            if (print_with_hours)
              snprintf(buf, sizeof(buf), FORMAT_TIME_HMMSS((int64_t)sec));
            else
              snprintf(buf, sizeof(buf), FORMAT_TIME_MMSS((int64_t)sec));
            break;
          }
        }
        out += buf;
        break;
      }

      // Percentage of time spent out of the predicted time total
      case 'P': {
        snprintf(buf, sizeof(buf), "%3i%%",
                 (int)(100. * time_predicted_percentage_));
        out += buf;
        break;
      }

      default:
        Fatal("unknown placeholder '%%%c' in $NINJA_STATUS", *s);
        return "";
      }
    } else {
      out.push_back(*s);
    }
  }

  return out;
}

string StatusPrinter::FormatStatusVariable(StringPiece name) const {
  char buf[32];

  if (name == "started") {
    snprintf(buf, sizeof(buf), "%d", started_edges_);
    return buf;
  }
  if (name == "total") {
    snprintf(buf, sizeof(buf), "%d", total_edges_);
    return buf;
  }
  if (name == "running") {
    snprintf(buf, sizeof(buf), "%d", running_edges_);
    return buf;
  }
  if (name == "remaining") {
    snprintf(buf, sizeof(buf), "%d", total_edges_ - started_edges_);
    return buf;
  }
  if (name == "finished") {
    snprintf(buf, sizeof(buf), "%d", finished_edges_);
    return buf;
  }
  if (name == "rate") {
    SnprintfRate(finished_edges_ / (time_millis_ / 1e3), buf, "%.1f");
    return buf;
  }
  if (name == "current_rate") {
    current_rate_.UpdateRate(finished_edges_, time_millis_);
    SnprintfRate(current_rate_.rate(), buf, "%.1f");
    return buf;
  }
  if (name == "progress") {
    int percent = 0;
    if (finished_edges_ != 0 && total_edges_ != 0)
      percent = (100 * finished_edges_) / total_edges_;
    snprintf(buf, sizeof(buf), "%3i%%", percent);
    return buf;
  }
  if (name == "predicted_progress") {
    snprintf(buf, sizeof(buf), "%3i%%",
             (int)(100. * time_predicted_percentage_));
    return buf;
  }

  if (name == "elapsed" || name == "elapsed_seconds" ||
      name == "eta" || name == "eta_seconds") {
    double elapsed_sec = time_millis_ / 1e3;
    double eta_sec = -1;
    if (time_predicted_percentage_ != 0.0) {
      double total_wall_time = time_millis_ / time_predicted_percentage_;
      eta_sec = (total_wall_time - time_millis_) / 1e3;
    }
    const bool print_with_hours =
        elapsed_sec >= 60 * 60 || eta_sec >= 60 * 60;
    const bool is_eta = (name == "eta" || name == "eta_seconds");
    double sec = is_eta ? eta_sec : elapsed_sec;
    if (sec < 0)
      return "?";
    if (name == "elapsed_seconds" || name == "eta_seconds") {
      snprintf(buf, sizeof(buf), "%.3f", sec);
    } else if (print_with_hours) {
      snprintf(buf, sizeof(buf), FORMAT_TIME_HMMSS((int64_t)sec));
    } else {
      snprintf(buf, sizeof(buf), FORMAT_TIME_MMSS((int64_t)sec));
    }
    return buf;
  }

  Fatal("unknown variable '%s' in --status format", name.AsString().c_str());
  return "";
}

void StatusPrinter::PrintStatus(const Edge* edge, int64_t time_millis) {
  if (explanations_) {
    explanations_->ExplainEdge(edge);
  }

  if (config_.verbosity == BuildConfig::QUIET
      || config_.verbosity == BuildConfig::NO_STATUS_UPDATE)
    return;

  bool force_full_command = config_.verbosity == BuildConfig::VERBOSE;

  string description = edge->GetBinding("description");
  if (description.empty() || force_full_command)
    description = edge->GetBinding("command");

  printer_.Print(FormatStatus(description, time_millis),
                 force_full_command ? LinePrinter::FULL : LinePrinter::ELIDE);
}

string StatusPrinter::FormatStatus(const string& description,
                                   int64_t time_millis) {
  RecalculateProgressPrediction();

  if (status_eval_) {
    // For `--status`, the description is only shown if the user includes
    // `$description` in the format string. In verbose mode (or when the
    // description is empty) `$description` resolves to the command, matching
    // the NINJA_STATUS / default behaviour.
    StatusFormatEnv env(this, description);
    return status_eval_->Evaluate(&env);
  }
  return FormatProgressStatus(progress_status_format_, time_millis) +
         description;
}

void StatusPrinter::NewLine() {
  printer_.PrintOnNewLine("");
}

void StatusPrinter::Warning(const char* msg, ...) {
  va_list ap;
  va_start(ap, msg);
  ::Warning(msg, ap);
  va_end(ap);
}

void StatusPrinter::Error(const char* msg, ...) {
  va_list ap;
  va_start(ap, msg);
  ::Error(msg, ap);
  va_end(ap);
}

void StatusPrinter::Info(const char* msg, ...) {
  va_list ap;
  va_start(ap, msg);
  ::Info(msg, ap);
  va_end(ap);
}
