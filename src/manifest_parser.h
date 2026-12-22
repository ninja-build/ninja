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

#ifndef NINJA_MANIFEST_PARSER_H_
#define NINJA_MANIFEST_PARSER_H_

#include "parser.h"

#include <memory>
#include <vector>

#include "eval_env.h"

struct BindingEnv;

enum DupeEdgeAction {
  kDupeEdgeActionWarn,
  kDupeEdgeActionError,
};

enum PhonyCycleAction {
  kPhonyCycleActionWarn,
  kPhonyCycleActionError,
};

struct ManifestParserOptions {
  PhonyCycleAction phony_cycle_action_ = kPhonyCycleActionWarn;
};

/// Reads lists of paths from a Lexer into a vector of EvalStrings. Usage:
///  1) Call Clear().
///  2) Call ReadPaths() as many times as necessary.
///  3) Access the paths read so far using size() and operator[].
/// The EvalStrings are kept across Clear() calls, so that reading paths
/// doesn't have to allocate most of the time.
struct PathsReader {
  /// Forget all paths read so far.
  void Clear() { size_ = 0; }

  /// Read paths from \a lexer until an empty one, and return how many were
  /// read. On failure, set \a err and return -1.
  int ReadPaths(Lexer* lexer, std::string* err);

  /// The number of paths read since the last Clear().
  size_t size() const { return size_; }

  const EvalString& operator[](size_t i) const { return paths_[i]; }

 private:
  size_t size_ = 0;
  /// Only the first size_ entries are valid.
  std::vector<EvalString> paths_;
};

/// Parses .ninja files.
struct ManifestParser : public Parser {
  ManifestParser(State* state, FileReader* file_reader,
                 ManifestParserOptions options = ManifestParserOptions());

  /// Parse a text string of input.  Used by tests.
  bool ParseTest(const std::string& input, std::string* err) {
    quiet_ = true;
    return Parse("input", input, err);
  }

  /// Retrieve the expanded value of a top-level variable from the
  /// manifest. Returns an empty string if the variable is not defined.
  /// Must be called only after a successful Load() call.
  std::string LookupVariable(const std::string& varname);

 private:
  /// Parse a file, given its contents as a string.
  bool Parse(const std::string& filename, const std::string& input,
             std::string* err);

  /// Parse various statement types.
  bool ParsePool(std::string* err);
  bool ParseRule(std::string* err);
  bool ParseLet(std::string* key, EvalString* val, std::string* err);
  bool ParseEdge(std::string* err);
  bool ParseDefault(std::string* err);

  /// Parse either a 'subninja' or 'include' line.
  bool ParseFileInclude(bool new_scope, std::string* err);

  BindingEnv* env_;
  ManifestParserOptions options_;
  bool quiet_;

  // The outputs, inputs and validations of the edge being parsed, in that
  // order. Reused across invocations of ParseEdge().
  // subparser_ is also reused to get better reuse out of paths_.
  std::unique_ptr<ManifestParser> subparser_;
  PathsReader paths_;
};

#endif  // NINJA_MANIFEST_PARSER_H_
