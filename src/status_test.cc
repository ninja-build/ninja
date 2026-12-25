// Copyright 2011 Google Inc. All Rights Reserved.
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

#include "status.h"

#include "build.h"
#include "graph.h"
#include "status_printer.h"
#include "test.h"

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <cstdlib>
#include <cstring>

namespace {

constexpr char kConsolePlan[] =
    "rule echo\n"
    "  command = echo\n"
    "  pool = console\n"
    "build out: echo\n";

Edge* ConsolePoolEdge(StateTestWithBuiltinRules* fixture) {
  AssertParse(&fixture->state_, kConsolePlan);
  return fixture->GetNode("out")->in_edge();
}

}  // namespace

TEST(StatusTest, StatusFormatElapsed) {
  BuildConfig config;
  StatusPrinter status(config);

  status.BuildStarted();
  // Before any task is done, the elapsed time must be zero.
  EXPECT_EQ("[%/e0.000]", status.FormatProgressStatus("[%%/e%e]", 0));
  // Before any task is done, the elapsed time must be zero.
  EXPECT_EQ("[%/e00:00]", status.FormatProgressStatus("[%%/e%w]", 0));
}

TEST(StatusTest, StatusFormatReplacePlaceholder) {
  BuildConfig config;
  StatusPrinter status(config);

  EXPECT_EQ("[%/s0/t0/r0/u0/f0]",
            status.FormatProgressStatus("[%%/s%s/t%t/r%r/u%u/f%f]", 0));
}

TEST_F(StateTestWithBuiltinRules, ConsolePoolCustomNinjaStatusFinishedBeforeCompletion) {
#ifndef _WIN32
  const char* kPrev = getenv("NINJA_STATUS");
  setenv("NINJA_STATUS", "[started=%s running=%r finished=%f total=%t] ", 1);

  Edge* edge = ConsolePoolEdge(this);

  BuildConfig config;
  StatusPrinter status(config);
  status.BuildStarted();
  status.EdgeAddedToPlan(edge);
  status.BuildEdgeStarted(edge, 0);

  EXPECT_EQ("0", status.FormatStatusVariable("finished"));
  EXPECT_EQ("[started=1 running=1 finished=0 total=1] ",
            status.FormatProgressStatus(
                "[started=%s running=%r finished=%f total=%t] ", 0));

  if (kPrev)
    setenv("NINJA_STATUS", kPrev, 1);
  else
    unsetenv("NINJA_STATUS");
#endif
}

TEST_F(StateTestWithBuiltinRules, ConsolePoolNamedStatusFinishedBeforeCompletion) {
  Edge* edge = ConsolePoolEdge(this);

  BuildConfig config;
  config.progress_status_format =
      "[started=$started running=$running finished=$finished total=$total] ";
  StatusPrinter status(config);
  status.BuildStarted();
  status.EdgeAddedToPlan(edge);
  status.BuildEdgeStarted(edge, 0);

  EXPECT_EQ("0", status.FormatStatusVariable("finished"));
}

TEST_F(StateTestWithBuiltinRules, ConsolePoolDefaultStatusShowsOneOfOneAtStart) {
#ifndef _WIN32
  const char* kPrev = getenv("NINJA_STATUS");
  unsetenv("NINJA_STATUS");

  Edge* edge = ConsolePoolEdge(this);

  BuildConfig config;
  StatusPrinter status(config);
  status.BuildStarted();
  status.EdgeAddedToPlan(edge);

  int pipefd[2];
  ASSERT_EQ(0, pipe(pipefd));
  int saved_stdout = dup(STDOUT_FILENO);
  dup2(pipefd[1], STDOUT_FILENO);
  status.BuildEdgeStarted(edge, 0);
  fflush(stdout);
  dup2(saved_stdout, STDOUT_FILENO);
  close(pipefd[1]);
  close(saved_stdout);

  char buf[256];
  ssize_t nbytes = read(pipefd[0], buf, sizeof(buf) - 1);
  ASSERT_GT(nbytes, 0);
  buf[nbytes] = '\0';
  close(pipefd[0]);

  EXPECT_TRUE(strstr(buf, "[1/1]") != nullptr) << "status output: " << buf;

  if (kPrev)
    setenv("NINJA_STATUS", kPrev, 1);
#endif
}
