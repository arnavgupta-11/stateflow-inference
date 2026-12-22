// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <stdexcept>

#include "stateflow/json.hpp"

using namespace stateflow;

TEST(Json, ParsesScalarsAndContainers) {
    auto v = json::parse(R"({"a": 1, "b": 2.5, "c": "x\ny", "d": [true, false, null], "e": {"f": -3}})");
    EXPECT_EQ(v.get_int("a"), 1);
    EXPECT_DOUBLE_EQ(v.get_double("b"), 2.5);
    EXPECT_EQ(v.get_string("c"), "x\ny");
    ASSERT_TRUE(v.find("d")->is_array());
    EXPECT_EQ(v.find("d")->as_array().size(), 3u);
    EXPECT_TRUE(v.find("d")->as_array()[2].is_null());
    EXPECT_EQ(v.find("e")->get_int("f"), -3);
}

TEST(Json, LargeIntegersKeepPrecision) {
    auto v = json::parse(R"({"cap": 34359738368, "big": 9007199254740993})");
    EXPECT_EQ(v.get_int("cap"), 34359738368LL);
    EXPECT_EQ(v.get_int("big"), 9007199254740993LL);
}

TEST(Json, ExponentNumbersAreDoubles) {
    auto v = json::parse(R"({"x": 1e9})");
    EXPECT_EQ(v.get_int("x"), 1000000000);
}

TEST(Json, RoundTripPreservesStructure) {
    auto v = json::parse(R"({"k": [1, {"z": "q"}], "u": "é😀"})");
    auto again = json::parse(v.dump());
    EXPECT_EQ(again.dump(), v.dump());
    auto pretty = json::parse(v.dump(2));
    EXPECT_EQ(pretty.dump(), v.dump());
}

TEST(Json, RejectsMalformedInput) {
    EXPECT_THROW(json::parse("{"), json::ParseError);
    EXPECT_THROW(json::parse("[1,]"), json::ParseError);
    EXPECT_THROW(json::parse("{\"a\" 1}"), json::ParseError);
    EXPECT_THROW(json::parse("tru"), json::ParseError);
    EXPECT_THROW(json::parse("1 2"), json::ParseError);
    EXPECT_THROW(json::parse("\"unterminated"), json::ParseError);
}

TEST(Json, SetPathCreatesAndOverrides) {
    auto v = json::parse(R"({"scheduler": {"policy": "adaptive"}, "tiers": [{"cap": 1}]})");
    json::set_path(v, "scheduler.policy", "\"prefix\"");
    json::set_path(v, "scheduler.load_penalty_tokens", "100");
    json::set_path(v, "tiers.0.cap", "1e9");
    json::set_path(v, "new.nested.flag", "true");
    json::set_path(v, "name", "plain-text");
    EXPECT_EQ(v.find("scheduler")->get_string("policy"), "prefix");
    EXPECT_EQ(v.find("scheduler")->get_int("load_penalty_tokens"), 100);
    EXPECT_EQ(v.find("tiers")->as_array()[0].get_int("cap"), 1000000000);
    EXPECT_TRUE(v.find("new")->find("nested")->get_bool("flag"));
    EXPECT_EQ(v.get_string("name"), "plain-text");
    EXPECT_THROW(json::set_path(v, "tiers.5.cap", "1"), std::runtime_error);
}

TEST(Json, CloneIsDeep) {
    auto v = json::parse(R"({"a": {"b": 1}})");
    auto c = v.clone();
    json::set_path(c, "a.b", "2");
    EXPECT_EQ(v.find("a")->get_int("b"), 1);
    EXPECT_EQ(c.find("a")->get_int("b"), 2);
}
