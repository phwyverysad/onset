#include "ombra/panel_registry.h"

#include <doctest/doctest.h>

#include <string>

using namespace ombra;

namespace {

PanelRequest Asked(const std::string& json) {
    std::string error;
    auto        r = ReadPanelRequest(ParseJson(json), error);
    REQUIRE_MESSAGE(r, error);
    return *r;
}
PanelRequest Up(const std::string& panel, const std::string& text) {
    return Asked(R"({"type":"panel","id":7,"panel":")" + panel + R"(","layout":{"text":")" + text + R"("}})");
}
std::string Refusal(const std::string& json) {
    std::string error;
    CHECK_FALSE(ReadPanelRequest(ParseJson(json), error));
    return error;
}

}  // namespace

TEST_CASE("panel registry: a request puts a panel up, or takes it down by its name alone") {
    const PanelRequest up = Up("stats", "143");
    CHECK(up.id == "stats");
    REQUIRE(up.panel);
    CHECK_FALSE(up.panel->Find("type"));  // the pipe's own fields stay out, so a new number isn't a change
    CHECK_FALSE(up.panel->Find("id"));
    const PanelRequest down = Asked(R"({"type":"panel","id":8,"panel":"stats"})");
    CHECK(down.id == "stats");
    CHECK_FALSE(down.panel);

    CHECK(Refusal(R"({"panel":"stats","opacity":0.5})").find("\"layout\" is missing") == 0);
    CHECK(Refusal(R"({"panel":"Not Valid"})").find("\"panel\" must be") == 0);
    CHECK(Refusal(R"({"layout":{"text":"a"}})").find("panel") != std::string::npos);
    CHECK_FALSE(Refusal(R"({"panel":"stats","layout":null})").empty());
}

TEST_CASE("panel registry: only a difference is told") {
    int           changes = 0;
    PanelRegistry reg([&] { ++changes; });
    std::string   error;
    CHECK(reg.Set(1, "fps", Up("b", "1"), error));
    CHECK(reg.Set(1, "fps", Up("a", "1"), error));
    CHECK(changes == 2);
    CHECK(reg.Set(1, "fps", Up("a", "1"), error));
    CHECK(changes == 2);
    CHECK(reg.Set(1, "fps", Up("a", "2"), error));
    CHECK(changes == 3);
    REQUIRE(reg.All().size() == 2);
    CHECK(reg.All()[0].id == "a");
    CHECK(reg.All()[0].panel.Find("layout")->Find("text")->str == "2");
    CHECK(reg.Set(1, "fps", {"a", std::nullopt}, error));
    CHECK(reg.Set(1, "fps", {"a", std::nullopt}, error));  // gone already
    CHECK(changes == 4);
}

TEST_CASE("panel registry: each add-on has its own limit") {
    PanelRegistry reg;
    std::string   error;
    for (const char* id : {"a", "b", "c", "d"}) CHECK(reg.Set(1, "one", Up(id, "x"), error));
    CHECK_FALSE(reg.Set(1, "one", Up("e", "x"), error));
    CHECK(error == "an add-on can have 4 panels up at once");
    CHECK(reg.Set(1, "one", Up("d", "y"), error));  // one it has
    CHECK(reg.Set(2, "two", Up("e", "x"), error));
}

TEST_CASE("panel registry: a run's end takes only its own panels") {
    int           changes = 0;
    PanelRegistry reg([&] { ++changes; });
    std::string   error;
    CHECK(reg.Set(1, "fps", Up("a", "1"), error));
    CHECK(reg.Set(1, "fps", Up("b", "1"), error));
    CHECK(reg.Set(2, "fps", Up("b", "1"), error));  // a newer run, with the same content
    CHECK(changes == 2);
    reg.Drop(1);
    CHECK(changes == 3);
    REQUIRE(reg.All().size() == 1);
    CHECK(reg.All()[0].id == "b");
    reg.Drop(1);
    CHECK(changes == 3);
}
