/*
//@HEADER
// *****************************************************************************
//
//                          test_json_reader.nompi.cc
//                 DARMA/vt-lb => Virtual Transport/Load Balancers
//
// Copyright 2019-2024 National Technology & Engineering Solutions of Sandia, LLC
// (NTESS). Under the terms of Contract DE-NA0003525 with NTESS, the U.S.
// Government retains certain rights in this software.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// * Redistributions of source code must retain the above copyright notice,
//   this list of conditions and the following disclaimer.
//
// * Redistributions in binary form must reproduce the above copyright notice,
//   this list of conditions and the following disclaimer in the documentation
//   and/or other materials provided with the distribution.
//
// * Neither the name of the copyright holder nor the names of its
//   contributors may be used to endorse or promote products derived from this
//   software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// Questions? Contact darma@sandia.gov
//
// *****************************************************************************
//@HEADER
*/

#include <gtest/gtest.h>

#include <vt-lb/input/json_reader.h>

#include <limits>
#include <stdexcept>

namespace vt_lb::tests::unit {

TEST(TestJSONReader, rank_metadata_applies_to_every_phase_including_empty_ranks) {
  input::JSONReader reader(3);
  reader.readString(R"({
    "metadata": {
      "rank": 3, "rank_alpha": 0.5,
      "attributes": {"rank_alpha": 2, "rank_max_memory_bytes": 8589934592}
    },
    "phases": [{"id": 0, "tasks": []}, {"id": 4, "tasks": []}]
  })");

  EXPECT_EQ(reader.parseRankAlpha(), 0.5);
  for (int phase : {0, 4}) {
    auto pd = reader.parse(phase, 1024.0);
    ASSERT_NE(pd, nullptr);
    EXPECT_EQ(pd->getRank(), 3);
    EXPECT_DOUBLE_EQ(pd->getRankMaxMemoryAvailable(), 8589934592.0);
  }
}

TEST(TestJSONReader, vt_wrapped_attributes_preserve_explicit_zeros) {
  input::JSONReader reader(0);
  reader.readString(R"({
    "metadata": {"attributes": {"attributes": {
      "rank_alpha": 0, "rank_max_memory_bytes": 0.0
    }}},
    "phases": [{"id": 0}]
  })");

  EXPECT_EQ(reader.parseRankAlpha(), 0.0);
  auto pd = reader.parse(0, 1024.0);
  ASSERT_NE(pd, nullptr);
  EXPECT_DOUBLE_EQ(pd->getRankMaxMemoryAvailable(), 0.0);
}

TEST(TestJSONReader, rank_defaults_are_independent) {
  input::JSONReader reader(0);
  reader.readString(R"({
    "metadata": {"attributes": {"rank_alpha": 2}},
    "phases": [{"id": 0}]
  })");
  EXPECT_EQ(reader.parseRankAlpha(), 2.0);
  auto pd = reader.parse(0, 1024.0);
  ASSERT_NE(pd, nullptr);
  EXPECT_DOUBLE_EQ(pd->getRankMaxMemoryAvailable(), 1024.0);

  reader.readString(R"({
    "metadata": {"rank_max_memory_bytes": 512},
    "phases": [{"id": 0}]
  })");
  EXPECT_EQ(reader.parseRankAlpha(), std::nullopt);
  pd = reader.parse(0, 1024.0);
  ASSERT_NE(pd, nullptr);
  EXPECT_DOUBLE_EQ(pd->getRankMaxMemoryAvailable(), 512.0);
}

TEST(TestJSONReader, task_user_defined_fields_only_set_the_rank_footprint) {
  input::JSONReader reader(0);
  reader.readString(R"({
    "phases": [{"id": 0, "tasks": [{
      "entity": {"type": "object", "id": 1, "home": 0, "migratable": true},
      "node": 0, "resource": "cpu", "time": 1.0,
      "user_defined": {
        "rank_working_bytes": 64, "rank_alpha": 2, "rank_max_memory_bytes": 128
      }
    }]}]
  })");

  auto const unlimited = std::numeric_limits<double>::infinity();
  auto pd = reader.parse(0, unlimited);
  ASSERT_NE(pd, nullptr);
  EXPECT_EQ(reader.parseRankAlpha(), std::nullopt);
  EXPECT_DOUBLE_EQ(pd->getRankFootprintBytes(), 64.0);
  EXPECT_EQ(pd->getRankMaxMemoryAvailable(), unlimited);
}

TEST(TestJSONReader, rejects_invalid_rank_values) {
  input::JSONReader reader(0);
  reader.readString(R"({
    "metadata": {"rank_alpha": -1, "attributes": {"rank_max_memory_bytes": "big"}},
    "phases": [{"id": 0}]
  })");

  EXPECT_THROW(reader.parseRankAlpha(), std::runtime_error);
  EXPECT_THROW(reader.parse(0), std::runtime_error);
}

} /* end namespace vt_lb::tests::unit */
