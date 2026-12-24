#!/bin/bash -eu
# Copyright 2020 Google Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
################################################################################

cmake -Bbuild-cmake -H.
cmake --build build-cmake

cd $SRC/ninja/misc

# Compile each fuzzer
for fuzzer in depfile_fuzzer build_log_fuzzer deps_log_fuzzer util_fuzzer graph_fuzzer; do
    $CXX $CXXFLAGS -fdiagnostics-color -I/src/ninja/src -o ${fuzzer}.o -c ${fuzzer}.cc
done
$CXX $CXXFLAGS -fdiagnostics-color -I/src/ninja/src -o fuzzer.o -c manifest_fuzzer.cc
$CXX $CXXFLAGS -fdiagnostics-color -I/src/ninja/src -o depfile_parser_fuzzer.o -c oss-fuzz/depfile_parser_fuzzer.cc

# Archive only the library objects (never the harness objects), so each
# harness links deterministically against exactly one LLVMFuzzerTestOneInput.
find ../build-cmake -name "*.o" -exec ar rcs fuzz_lib.a {} \;

for fuzzer in depfile_fuzzer build_log_fuzzer deps_log_fuzzer util_fuzzer graph_fuzzer; do
    $CXX $CXXFLAGS $LIB_FUZZING_ENGINE ${fuzzer}.o -o $OUT/${fuzzer} fuzz_lib.a
done
$CXX $CXXFLAGS $LIB_FUZZING_ENGINE fuzzer.o -o $OUT/fuzzer fuzz_lib.a
$CXX $CXXFLAGS $LIB_FUZZING_ENGINE depfile_parser_fuzzer.o -o $OUT/depfile_parser_fuzzer fuzz_lib.a

zip $OUT/fuzzer_seed_corpus.zip $SRC/sample_ninja_build
