// settings_model.h's free functions (the AI editor's preset-default round
// trip) and the provider-rule mirrors in settings_pages.cpp: no live dialog
// needed.
#include "app/llm/provider.h"
#include "screens/settings/settings_model.h"
#include "support/test.h"

using namespace settings;

TEST("settings_model: normalizeAgainstDefault stores \"\" for the default, else the typed value") {
    CHECK_STR(normalizeAgainstDefault("gpt-5.6-terra", "gpt-5.6-terra"), "");
    CHECK_STR(normalizeAgainstDefault("gpt-5.6-sol", "gpt-5.6-terra"), "gpt-5.6-sol");
    CHECK_STR(normalizeAgainstDefault("", ""), "");
}

TEST("settings_model: expandAgainstDefault reads \"\" back as the default") {
    CHECK_STR(expandAgainstDefault("", "gpt-5.6-terra"), "gpt-5.6-terra");
    CHECK_STR(expandAgainstDefault("gpt-5.6-sol", "gpt-5.6-terra"), "gpt-5.6-sol");
}

TEST("settings_model: a preset field round-trips through store then read") {
    const std::string def     = "gpt-5.6-terra";
    // Set to the preset default: stored empty, read back as the default.
    const std::string stored1 = normalizeAgainstDefault(def, def);
    CHECK_STR(expandAgainstDefault(stored1, def), def);
    // Set to something else: stored and read back unchanged.
    const std::string stored2 = normalizeAgainstDefault("custom-model", def);
    CHECK_STR(expandAgainstDefault(stored2, def), "custom-model");
    // A later change to the preset's default is picked up for the row that
    // was left at the (old) default, but not for the explicit override.
    const std::string newDef = "gpt-6-astra";
    CHECK_STR(expandAgainstDefault(stored1, newDef), newDef);
    CHECK_STR(expandAgainstDefault(stored2, newDef), "custom-model");
}

TEST("settings_model: llm::activeOf -- the default provider while connected, else the first") {
    llm::Provider a, b;
    a.id       = "anthropic";
    a.isPreset = true; // so connected() checks apiKey, not baseUrl
    b.id       = "openai";
    b.isPreset = true;
    b.apiKey   = "sk-xyz"; // only b is connected
    std::vector<llm::Provider> ps{a, b};
    const llm::Provider       *active = llm::activeOf(ps, "anthropic");
    REQUIRE(active != nullptr);
    CHECK_STR(active->id, "openai"); // default not connected: falls to the first connected

    a.apiKey = "sk-abc";
    ps       = {a, b};
    active   = llm::activeOf(ps, "anthropic");
    REQUIRE(active != nullptr);
    CHECK_STR(active->id, "anthropic"); // default connected: wins

    const std::vector<llm::Provider> empty;
    CHECK(llm::activeOf(empty, "anthropic") == nullptr);
}

TEST(
    "settings_model: llm::sttProviderOf -- the first connected provider whose format transcribes"
) {
    llm::Provider claude, custom;
    claude.id       = "anthropic";
    claude.isPreset = true;
    claude.apiKey   = "sk-ant";
    claude.format   = llm::Format::AnthropicMessages; // no transcription endpoint
    custom.id       = "custom-1";
    custom.baseUrl  = "http://localhost:8000/v1";
    custom.format   = llm::Format::OpenAiChat;
    const std::vector<llm::Provider> claudeOnly{claude};
    CHECK(llm::sttProviderOf(claudeOnly) == nullptr);
    const std::vector<llm::Provider> both{claude, custom};
    const llm::Provider             *p = llm::sttProviderOf(both);
    REQUIRE(p != nullptr);
    CHECK_STR(p->id, "custom-1");
}
