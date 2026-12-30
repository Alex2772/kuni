//
// Tests for the page lifecycle (PageLifecycle): the nightly entity pass — three entries naming a person give a
// page built by code from the digest pyramid, one or two give a candidate; the conservative folding never merges
// two names; the harness never overwrites a page file; a poison entry is given up without holding the pass
// hostage (an unparsable answer is not retried; a transport failure is, once); five failed requests stop it;
// grown pages and candidates are listed once in their windows; the
// dump carries the list in its tail and journals what she made of it; the refresh rebuilds a harness-owned page
// when the digests naming its subject change, keeping the file name and the frontmatter, and never touches a
// hand-made or hand-edited page without --force; the state round-trips and survives a pass that throws; the
// bootstrap adopts the diary without a model call. Offline: OpenAIMock (extraction only — pages are written by
// code, no model writes a page), fictional cast only.
//

#include <PageLifecycle.h>
#include <DiaryOrganizer.h>
#include <SleepConsolidation.h>
#include <config.h>
#include <prompts.h>

#include "OpenAIMock.h"
#include "common.h"
#include "tools/page_common.h"
#include "util/await_synchronously.h"
#include "util/diary_save_entries.h"
#include "util/fold_case.h"

#include <AUI/IO/AFileInputStream.h>
#include <AUI/IO/AFileOutputStream.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <functional>

using namespace std::chrono_literals;

namespace {

/**
 * @brief 2033: every entry id the tests save is newer than any page file the test machine writes right now, so
 *       the "new for the page" comparison never depends on the wall clock of the runner.
 */
constexpr std::int64_t BASE = 2'000'000'000;

/**
 * @brief The pass's pinned "now": after every entry the tests save, within one pass window.
 */
constexpr std::int64_t NOW = BASE + 10'000;

AArc<IOpenAIChat::StreamingResponse> makeStreamingResponse(AString content) {
    auto result = _new<IOpenAIChat::StreamingResponse>();
    IOpenAIChat::Message message;
    message.role = IOpenAIChat::Message::Role::ASSISTANT;
    message.content = std::move(content);
    IOpenAIChat::Response response;
    response.choices = { IOpenAIChat::Response::Choice {
      .index = 0, .message = std::move(message), .finish_reason = "stop" } };
    result->response.raw = std::move(response);
    result->completed = AFuture<>::fromValue();
    return result;
}

APath makeLifecycleDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

bool isExtractionPrompt(const IOpenAIChat::Params& params) { return params.systemPrompt.contains("Выпиши из записи"); }

/**
 * @brief One lifecycle fixture: a scratch diary, a chat mock that only ever sees extraction requests (pages are
 *       built by code), an embedding mock and the pinned clock. `onChat` answers per request; an unset one fails
 *       the request the way a gone endpoint does.
 */
struct Fixture {
    APath diaryDir;
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary;
    std::function<AString(const IOpenAIChat::Params&, const IOpenAIChat::Session&)> onChat;
    int requests = 0;
    AVector<IOpenAIChat::Session> chatContexts;

    explicit Fixture(AStringView name)
      : diaryDir(makeLifecycleDiaryDir(name)), diary(Diary::Init { .diaryDir = diaryDir, .openAI = openAI }) {
        ON_CALL(*openAI, chatStreaming)
            .WillByDefault([&](IOpenAIChat::Params params, IOpenAIChat::Session messages) -> _<IOpenAIChat::StreamingResponse> {
                ++requests;
                chatContexts.push_back(messages);
                if (!onChat) {
                    throw AException("no handler: unexpected chat request");
                }
                return makeStreamingResponse(onChat(params, messages));
            });
        ON_CALL(*openAI, embedding).WillByDefault([](auto&&...) {
            return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3));
        });
    }

    void saveEntry(std::int64_t id, AString body) {
        diary.save(Diary::EntryEx { .id = "{}"_format(id), .freeformBody = std::move(body) });
        // Diary::save only writes the file: the cached listing must be invalidated, or the next pass
        // would not see the entries saved between the passes (in production the dump path reloads)
        diary.reload();
    }

    /**
     * @brief A hand-written digest note, the way the pyramid builder leaves one: a heading, the text (bullets or
     *       prose, `[[links]]` in place), the sources.
     */
    void saveDigest(AStringView fileName, AStringView text) {
        const auto dir = diaryDir / "digests";
        dir.makeDirs();
        AFileOutputStream(dir / "{}.md"_format(AString(fileName))) << AString(text);
    }

    page_lifecycle::PassResult pass(page_lifecycle::PassOptions options) {
        options.diaryDir = diaryDir;
        options.openAI = openAI;
        if (!options.now.hasValue()) {
            options.now = NOW;
        }
        options.session = maintenance_log::Session { .id = "pass-test", .trigger = "test" };
        return util::await_synchronously(page_lifecycle::runPass(std::move(options), diary));
    }

    page_lifecycle::PassResult pass() { return pass(page_lifecycle::PassOptions {}); }

    page_lifecycle::RefreshResult refresh(page_lifecycle::RefreshOptions options) {
        options.diaryDir = diaryDir;
        if (!options.now.hasValue()) {
            options.now = NOW;
        }
        options.session = maintenance_log::Session { .id = "refresh-test", .trigger = "test" };
        return util::await_synchronously(page_lifecycle::refreshPages(std::move(options), diary));
    }

    page_lifecycle::State state() const { return page_lifecycle::readState(diaryDir); }

    [[nodiscard]]
    AString pageFileText(AStringView title) const {
        return AString::fromUtf8(AByteBuffer::fromStream(
            AFileInputStream(diaryDir / "pages" / "{}.md"_format(Diary::sanitizeFileName(AString(title))))));
    }
};

AOptional<AJson> findEvent(const APath& journalFile, AStringView name) {
    for (const auto& line : readMaintenanceJournal(journalFile)) {
        if (line["event"].asString() == AString(name)) {
            return line;
        }
    }
    return std::nullopt;
}

AVector<AJson> eventsOf(const APath& journalFile, AStringView name) {
    AVector<AJson> result;
    for (const auto& line : readMaintenanceJournal(journalFile)) {
        if (line["event"].asString() == AString(name)) {
            result << line;
        }
    }
    return result;
}

/**
 * @brief The extraction answer naming `name` in every entry whose prompt carries the marker (an empty name
 *       answers `[]`). The pairs are copied: an initializer_list captured by a lambda dangles.
 */
std::function<AString(const IOpenAIChat::Params&, const IOpenAIChat::Session&)>
namingByBody(std::initializer_list<std::pair<AString, AString>> bodyMarkerToName) {
    AVector<std::pair<AString, AString>> markers = bodyMarkerToName;
    return [markers](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        EXPECT_TRUE(isExtractionPrompt(params)) << "unexpected request: not an extraction";
        const auto prompt = messages.last().content;
        for (const auto& [marker, name] : markers) {
            if (prompt.contains(marker)) {
                if (name.empty()) {
                    return "[]";
                }
                return R"([{"name": ")" + name + R"("}])";
            }
        }
        return "[]";
    };
}

}   // namespace

// ---------------------------------------------------------------- page creation

TEST(PageLifecycleUnit, StateRoundTripsEscapedMapKeys) {
    const auto dir = makeLifecycleDiaryDir("page_lifecycle_escaped_keys");
    const AString key = "path\\asset\"quoted\"\n";
    page_lifecycle::State state;
    state.names[key].spellings << key;
    state.names[key].spellingCounts << 1;
    state.pages[key].title = key;
    state.entryFailures[key] = 2;

    page_lifecycle::saveState(dir, state);
    const auto serialized = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(dir / ".kuni" / "pages_state.json")));
    EXPECT_TRUE(serialized.contains(AJson::toString(AJson(key)) + ":"));
    const auto loaded = page_lifecycle::readState(dir);
    ASSERT_TRUE(loaded.names.contains(key));
    EXPECT_EQ(loaded.names.at(key).spellings, AStringVector { key });
    ASSERT_TRUE(loaded.pages.contains(key));
    EXPECT_EQ(loaded.pages.at(key).title, key);
    ASSERT_TRUE(loaded.entryFailures.contains(key));
    EXPECT_EQ(loaded.entryFailures.at(key), 2);
}

TEST(PageLifecycleUnit, ThreeEntriesCreatePageFromTheBuilder) {
    MaintenanceJournalGuard guard("pages_lifecycle_create.jsonl");
    Fixture f("pages_lifecycle_create_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса again: у неё рыжий хвост и лукавые глаза");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = [](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        EXPECT_TRUE(isExtractionPrompt(params));
        return messages.last().content.contains("номер ноль") ? R"([{"name": "Лиса", "also": ["FoxRunner"]}])" : R"([{"name": "лиса"}])";
    };

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    ASSERT_EQ(result.createdTitles.size(), 1);
    EXPECT_EQ(result.createdTitles.first(), "Лиса");
    EXPECT_EQ(result.requests, 3);   // three extractions: no model writes the page

    auto pages = f.diary.pages().list();
    ASSERT_EQ(pages.size(), 1);
    const auto& page = pages.front();
    EXPECT_EQ(page.title, "Лиса");   // the pass's name
    ASSERT_EQ(page.aliases.size(), 1);
    EXPECT_EQ(page.aliases.first(), "FoxRunner");
    EXPECT_FALSE(page.id().hasValue());   // an entity page carries no key
    // With no matching digest, the opening quotes an original entry.
    EXPECT_TRUE(page.note.startsWith("Лиса гуляла по парку номер ноль"));
    EXPECT_NE(page.note.find("[[2033-05-18 03-33-20 Лиса гуляла по парку номер ноль]]"), AString::NPOS);
    EXPECT_NE(page.note.find("[[2033-05-18 03-35-00 Лиса again у неё рыжий хвост и лукавые глаза]]"), AString::NPOS);
    EXPECT_TRUE(page.note.contains("записей: 3"));

    auto written = findEvent(guard.file, "page.written");
    ASSERT_TRUE(written.hasValue());
    EXPECT_EQ((*written)["title"].asString(), "Лиса");
    EXPECT_EQ((*written)["created"].asBool(), true);

    auto passEvent = findEvent(guard.file, "pages.pass");
    ASSERT_TRUE(passEvent.hasValue());
    EXPECT_EQ((*passEvent)["created_titles"][0].asString(), "Лиса");
    EXPECT_EQ((*passEvent)["entries_scanned"].asInt(), 3);

    // the name became a page, and the page is harness-owned: the ownership fingerprints ride in the state
    const auto state = f.state();
    EXPECT_TRUE(state.names.empty());
    EXPECT_TRUE(state.pending.empty());
    EXPECT_EQ(state.scanned.size(), 3);
    ASSERT_EQ(state.pages.size(), 1);
    EXPECT_FALSE(state.pages.at("лиса").ownedBodyFp.empty());
}

TEST(PageLifecycleUnit, PageIsBuiltFromDigestUnitsVerbatim) {
    Fixture f("pages_lifecycle_digest_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.saveDigest(
        "digest-L4-0001 Верх",
        "# Верх\n- Лиса — соседка сверху\n- [[Белка]] воровала корм у [[Лиса|Лисы]] с балкона\n\n"
        "## Sources\n- [[2000000000]]\n");
    f.onChat = namingByBody({ { "Лиса", "Лиса" } });

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    EXPECT_EQ(result.requests, 3);   // extractions only
    const auto page = f.diary.pages().list().front();
    // the unit that names the subject goes in verbatim, its [[links]] untouched, with the builder's own trailing
    // link to the digest note name as it is on disk
    EXPECT_NE(page.note.find("- Лиса — соседка сверху ([[digest-L4-0001 Верх]])"), AString::NPOS);
    EXPECT_NE(page.note.find("- [[Белка]] воровала корм у [[Лиса|Лисы]] с балкона ([[digest-L4-0001 Верх]])"), AString::NPOS);
}

TEST(PageLifecycleUnit, ForeignDigestUnitsAreLeftOut) {
    Fixture f("pages_lifecycle_foreign_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.saveDigest("digest-L4-0002 Чужое", "# Чужое\n- Белка воровала корм с балкона\n\n## Sources\n- [[2000000000]]\n");
    f.onChat = namingByBody({ { "Лиса", "Лиса" } });

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    const auto page = f.diary.pages().list().front();
    // a unit that does not name the subject never enters the page
    EXPECT_EQ(page.note.find("Белка"), AString::NPOS);
    EXPECT_EQ(page.note.find("digest-L4-0002"), AString::NPOS);
    EXPECT_TRUE(page.note.contains("## See also"));
}

TEST(PageLifecycleUnit, ShortSpellingsAreNeverAliases) {
    Fixture f("pages_lifecycle_aliases_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session& messages) -> AString {
        // the model hands an over-short spelling over: it must not become an alias
        return messages.last().content.contains("номер ноль") ? R"([{"name": "Лиса", "also": ["FoxRunner", "ая"]}])" : R"([{"name": "лиса"}])";
    };

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    const auto page = f.diary.pages().list().front();
    EXPECT_EQ(page.title, "Лиса");
    ASSERT_EQ(page.aliases.size(), 1);
    EXPECT_EQ(page.aliases.first(), "FoxRunner");
}

TEST(PageLifecycleUnit, OneAndTwoEntriesAreCandidates) {
    Fixture f("pages_lifecycle_candidates_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Белка собирала орехи на балконе");
    f.saveEntry(BASE + 200, "Белка снова была на балконе, наглая");
    f.onChat = namingByBody({ { "Незнакомец", "Незнакомец" }, { "Белка", "Белка" } });

    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    EXPECT_EQ(result.requests, 3);   // no page requests: pages are written by code
    ASSERT_EQ(result.candidatesTitles.size(), 2);
    EXPECT_EQ(result.candidatesTitles[0], "Белка");        // two entries first
    EXPECT_EQ(result.candidatesTitles[1], "Незнакомец");   // then the single one

    const auto state = f.state();
    ASSERT_EQ(state.names.size(), 2);
    EXPECT_EQ(state.names.at("белка").entries.size(), 2);
    EXPECT_EQ(state.names.at("незнакомец").entries.size(), 1);
    ASSERT_EQ(state.pending.candidates.size(), 2);
    EXPECT_EQ(state.pending.candidates[0].entries.size(), 2);

    const auto tail = page_lifecycle::renderListTail(state.pending);
    EXPECT_TRUE(tail.contains("Белка"));
    EXPECT_TRUE(tail.contains("Незнакомец"));
    EXPECT_TRUE(tail.contains("[["));   // the candidates carry links to their entries
}

TEST(PageLifecycleUnit, ASharedNameCannotBecomeAnotherPageOrAnAlias) {
    Fixture f("pages_lifecycle_shared_name_diary");
    f.diary.pages().save({ .title = "Лиса (студия)", .note = "Студия живописи." });
    f.diary.pages().save({ .title = "Лиса (журнал)", .note = "Издание о спорте." });
    for (int i = 0; i < 3; ++i) {
        f.saveEntry(BASE + i, "Белка и Лиса обсуждали программу выставки.");
    }
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return R"([{"name":"Лиса"},{"name":"Белка","also":["Лиса"]}])";
    };
    const auto result = f.pass();
    EXPECT_EQ(result.createdTitles, AStringVector { "Белка" });
    EXPECT_FALSE(f.state().names.contains("лиса"));
    for (const auto& page : f.diary.pages().list()) {
        EXPECT_TRUE(page.aliases.empty());
    }
}

TEST(PageLifecycleUnit, FunctionWordsNeverBecomeNames) {
    Fixture f("pages_lifecycle_function_words_diary");
    f.saveEntry(BASE + 0, "мне написали странное сообщение вечером");
    f.saveEntry(BASE + 100, "мне снова пришло то же самое");
    f.saveEntry(BASE + 200, "мне это надоело окончательно");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return R"([{"name": "мне"}])";
    };

    const auto result = f.pass();

    // a pronoun names nothing: no group, no page
    EXPECT_EQ(result.requests, 3);
    EXPECT_EQ(result.pagesCreated, 0);
    const auto state = f.state();
    EXPECT_TRUE(state.names.empty());
    EXPECT_TRUE(state.pending.empty());
    EXPECT_EQ(state.scanned.size(), 3);
}

TEST(PageLifecycleUnit, FunctionWordsAreFilteredFromAliasMaterial) {
    Fixture f("pages_lifecycle_alias_words_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        // the model hands the pronouns over as spellings of a real entity: they must not become aliases
        return R"([{"name": "Лиса", "also": ["мне", "мной", "FoxRunner"]}])";
    };

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    const auto page = f.diary.pages().list().front();
    ASSERT_EQ(page.aliases.size(), 1);
    EXPECT_EQ(page.aliases.first(), "FoxRunner");
}

TEST(PageLifecycleUnit, NameContainingAFunctionWordIsKept) {
    Fixture f("pages_lifecycle_minister_diary");
    f.saveEntry(BASE + 0, "министр мне обещал новую школу");
    f.saveEntry(BASE + 100, "министр мне снова обещал, но уже дождь");
    f.onChat = namingByBody({ { "министр", "министр мне" } });

    const auto result = f.pass();

    // «министр мне» merely contains a function word: the name stays
    EXPECT_EQ(result.pagesCreated, 0);
    const auto state = f.state();
    ASSERT_EQ(state.names.size(), 1);
    EXPECT_EQ(state.names.at("министр мне").entries.size(), 2);
    ASSERT_EQ(state.pending.candidates.size(), 1);
    EXPECT_EQ(state.pending.candidates.first().name, "министр мне");
}

TEST(PageLifecycleUnit, NoMergeByContainment) {
    Fixture f("pages_lifecycle_containment_diary");
    f.saveEntry(BASE + 0, "Пётр Смирнов пришёл на встречу");
    f.saveEntry(BASE + 100, "Пётр позвонил вечером");
    f.saveEntry(BASE + 200, "пётр смирнов написал в чат");
    f.onChat = namingByBody(
        { { "пришёл на встречу", "Пётр Смирнов" },
          { "позвонил вечером", "Пётр" },
          { "написал в чат", "пётр смирнов" } });

    const auto result = f.pass();

    // «Пётр Смирнов» and «Пётр» are two names: containment is not a match, so no page for either (2 + 1 entries)
    EXPECT_EQ(result.pagesCreated, 0);
    const auto state = f.state();
    ASSERT_EQ(state.names.size(), 2);
    EXPECT_TRUE(state.names.contains("пётр смирнов"));
    EXPECT_TRUE(state.names.contains("пётр"));
    ASSERT_EQ(state.pending.candidates.size(), 2);
}

TEST(PageLifecycleUnit, SameNameDifferentCasesIsOneName) {
    Fixture f("pages_lifecycle_case_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку");
    f.saveEntry(BASE + 100, "лиса рисует акварелью");
    f.saveEntry(BASE + 200, "ЛИСА пьёт чай");
    f.onChat = namingByBody({ { "Лиса", "Лиса" }, { "лиса", "лиса" }, { "ЛИСА", "ЛИСА" } });

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    const auto state = f.state();
    EXPECT_TRUE(state.names.empty());   // one folded name, not three
    // by value: a reference into the listing temporary would dangle, and printing the dangling AString is
    // exactly what OOM'd the run on 11 Dec 2026 (gtest's printer trusts the corrupt size field)
    const auto page = f.diary.pages().list().front();
    // the display spelling is the most frequent one; all three met once, so the first seen wins
    EXPECT_EQ(page.title, "Лиса");
    EXPECT_EQ(page.aliases.size(), 0);   // лиса and ЛИСА fold to the title: case variants are never aliases
}

// ---------------------------------------------------------------- conservative matching, never overwrite

TEST(PageLifecycleUnit, NameMatchingPageAliasCountsForIt) {
    Fixture f("pages_lifecycle_alias_diary");
    f.diary.pages().save(Pages::Page {
      .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов" }, .note = "Соседка сверху, любит кошек." });
    f.saveEntry(BASE + 0, "Пётр Смирнов опять сверлил стену утром");
    f.saveEntry(BASE + 100, "Пётр Смирнов извинился вечером");
    f.saveEntry(BASE + 200, "Пётр Смирнов пообещал тишину");

    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    EXPECT_EQ(result.requests, 6);   // extractions only (the unset handler fails them): three entries, a
                                     // transport failure is retried once — no draft requests either way
    const auto state = f.state();
    EXPECT_TRUE(state.names.empty());
    EXPECT_TRUE(state.pending.empty());
    // the entries are newer than the page file, but three linked entries is not ten: not grown
    EXPECT_TRUE(state.pending.grown.empty());
}

TEST(PageLifecycleUnit, NeverOverwritesHandwrittenPage) {
    Fixture f("pages_lifecycle_overwrite_diary");
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Рукописная заметка, не трогать." });
    f.saveEntry(BASE + 0, "Лиса гуляла по парку");
    f.saveEntry(BASE + 100, "лиса рисует акварелью");
    f.pass();   // the group accumulates two entries: a candidate

    // the page appears between the passes (she wrote it herself); a third entry pushes the group over the
    // threshold — but the name now resolves to the page, so the pass must not build over her file
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Рукописная заметка, переписанная ею." });
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    const auto before = f.pageFileText("Лиса");
    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    EXPECT_EQ(f.pageFileText("Лиса"), before);   // byte-identical
    const auto state = f.state();
    EXPECT_TRUE(state.names.empty());   // the group dissolved into the page
}

// ---------------------------------------------------------------- poison entries, failed requests

TEST(PageLifecycleUnit, PoisonEntryIsRetriedAndGivenUp) {
    Fixture f("pages_lifecycle_poison_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку");
    f.saveEntry(BASE + 100, "Незнакомец написал мне первым, странный разговор");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session& messages) -> AString {
        if (messages.last().content.contains("Незнакомец")) {
            return "это не json вообще ни разу";
        }
        return R"([{"name": "Лиса"}])";
    };

    const auto first = f.pass();
    EXPECT_EQ(first.requests, 2);                   // the good entry + the poison entry's single attempt
    ASSERT_EQ(f.state().entryFailures.size(), 1);   // one poison entry with one failed pass
    EXPECT_EQ(f.state().entryFailures.begin()->second, 1);

    // NOW is pinned: the same entry fails again on every pass, until the third one gives it up
    const auto second = f.pass();
    EXPECT_EQ(second.requests, 1);
    const auto third = f.pass();
    EXPECT_EQ(third.requests, 1);
    EXPECT_EQ(f.state().entryFailures.size(), 0);   // given up after three failed passes
    EXPECT_EQ(f.state().scanned.size(), 2);

    const auto fourth = f.pass();
    EXPECT_EQ(fourth.requests, 0);   // the pass ends, nothing left to ask
}

TEST(PageLifecycleUnit, PoisonEntryReachesThreePassesBeforeGiveUp) {
    Fixture f("pages_lifecycle_poison_count_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString { return "не json"; };

    EXPECT_EQ(f.pass().requests, 1);
    ASSERT_EQ(f.state().entryFailures.size(), 1);
    EXPECT_EQ(f.state().entryFailures.begin()->second, 1);
    EXPECT_EQ(f.state().scanned.size(), 0);   // retried on a later pass

    EXPECT_EQ(f.pass().requests, 1);
    EXPECT_EQ(f.state().entryFailures.begin()->second, 2);

    EXPECT_EQ(f.pass().requests, 1);
    EXPECT_EQ(f.state().entryFailures.size(), 0);
    EXPECT_EQ(f.state().scanned.size(), 1);   // given up: the pass ends, the sleep is not held hostage
}

TEST(PageLifecycleUnit, FiveFailedRequestsStopThePass) {
    MaintenanceJournalGuard guard("pages_lifecycle_failures.jsonl");
    Fixture f("pages_lifecycle_failures_diary");
    for (int i = 0; i < 5; ++i) {
        f.saveEntry(BASE + i * 100, "Незнакомец номер {} написал мне"_format(i));
    }
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        throw AException("endpoint went away");
    };

    const auto result = f.pass();

    EXPECT_TRUE(result.stoppedByFailures);
    // one stream at a time: a gone endpoint costs two requests per entry (a transport failure is retried once),
    // the guard stops the pass during the third entry
    EXPECT_EQ(result.requests, 6);
    EXPECT_EQ(f.state().scanned.size(), 0);   // nothing was extracted; the rest waits for the next pass
    auto error = findEvent(guard.file, "maintenance.error");
    ASSERT_TRUE(error.hasValue());
    EXPECT_EQ((*error)["stage"].asString(), "pages.pass");
}

// The extraction answer must fit under the request cap: a pretty-printed answer of twenty entities does not fit
// in 300 tokens, and the real entries cut at exactly 300 tokens (`finish_reason: length`) failed every night.
TEST(PageLifecycleUnit, ExtractionRequestsCarryTheRaisedTokenCap) {
    Fixture f("pages_lifecycle_token_cap_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку");
    AVector<int> caps;
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        caps << params.maxOutputTokens;
        return R"([{"name": "Лиса"}])";
    };

    f.pass();

    ASSERT_FALSE(caps.empty());
    for (const auto cap : caps) {
        EXPECT_EQ(cap, 700);
    }
}

// A complete answer that does not parse is never asked again within the pass: the retry would send the same
// prompt at temperature 0 and get the same bytes back.
TEST(PageLifecycleUnit, UnparsableAnswerIsNotRetried) {
    Fixture f("pages_lifecycle_no_parse_retry_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString { return "не json"; };

    const auto result = f.pass();

    EXPECT_EQ(result.requests, 1);
    EXPECT_EQ(result.extractionFailures, 1);
    ASSERT_EQ(f.state().entryFailures.size(), 1);   // the entry is remembered for the later passes
    EXPECT_EQ(f.state().entryFailures.begin()->second, 1);
}

// A real answer closed an object while its inner array was still open, closed the array after it and left one
// stray `]` on top: the widest span does not parse, and the candidate spans walk back over the closing brackets
// until one does. The complete prefix is the answer; the broken tail is dropped, not salvaged.
TEST(PageLifecycleUnit, StrayClosingBracketIsTolerated) {
    Fixture f("pages_lifecycle_stray_bracket_diary");
    f.saveEntry(BASE + 0, "Мефодий и Прохор пришли вместе");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return R"([{"name": "Мефодий", "also": ["@мефодий", "Мефодий"]}, {"name": "Прохор Ильич", "also": ["[[Прохор]]", "@прохор", "Прохор"}] ])";
    };

    const auto result = f.pass();

    EXPECT_EQ(result.requests, 1);   // parsed whole: no retry, no poison
    const auto state = f.state();
    ASSERT_EQ(state.names.size(), 1);   // Мефодий from the complete prefix; the broken tail is dropped
    EXPECT_TRUE(state.names.contains("мефодий"));
    EXPECT_TRUE(state.entryFailures.empty());
    EXPECT_EQ(state.scanned.size(), 1);
}

// A transport failure is the one case a retry can differ: no answer arrived at all, so the request goes out once
// more before the entry is written off for this pass.
TEST(PageLifecycleUnit, TransportFailureIsRetriedOnce) {
    Fixture f("pages_lifecycle_transport_retry_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        throw AException("endpoint went away");
    };

    const auto result = f.pass();

    EXPECT_EQ(result.requests, 2);
    EXPECT_EQ(result.extractionFailures, 1);
    EXPECT_EQ(result.entriesLeft, 1);               // the entry waits for the next pass
    EXPECT_TRUE(f.state().entryFailures.empty());   // a dead endpoint is not the entry's poison
}

// The pass says how many entries it gave up ({@link ENTRY_GIVE_UP_AFTER} failed passes each): a supervisor must
// never read `entries_left = 0` as "everything extracted" when entries were dropped.
TEST(PageLifecycleUnit, GivenUpEntriesAreCountedInThePassSummary) {
    MaintenanceJournalGuard guard("pages_lifecycle_given_up.jsonl");
    Fixture f("pages_lifecycle_given_up_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString { return "не json"; };

    f.pass();
    f.pass();
    const auto third = f.pass();   // the third failed pass gives the entry up

    const auto passes = eventsOf(guard.file, "pages.pass");
    ASSERT_EQ(passes.size(), 3);
    EXPECT_EQ(passes[2]["entries_left"].asInt(), 0);   // nothing waits: the entry was dropped, not extracted
    EXPECT_EQ(passes[2]["entries_given_up"].asInt(), 1);
    EXPECT_EQ(third.entriesLeft, 0);
    EXPECT_EQ(third.entriesGivenUp, 1);   // the pass summary says so too
}

// ---------------------------------------------------------------- grown pages

TEST(PageLifecycleUnit, GrownPageIsListed) {
    Fixture f("pages_lifecycle_grown_diary");
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Соседка сверху." });
    f.diary.pages().save(Pages::Page { .title = "Белка", .note = "Воровала корм с балкона." });
    for (int i = 0; i < 10; ++i) {
        f.saveEntry(BASE + i * 100, "Лиса пришла номер {} [[Лиса]]"_format(i));
    }
    for (int i = 0; i < 9; ++i) {
        f.saveEntry(BASE + 1'000 + i * 100, "Белка пришла номер {} [[Белка]]"_format(i));
    }
    f.onChat = namingByBody({ { "Лиса пришла", "" }, { "Белка пришла", "" } });

    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    ASSERT_EQ(result.grownTitles.size(), 1);
    EXPECT_EQ(result.grownTitles.first(), "Лиса");   // ten linked entries newer than the file, nine is not enough
    EXPECT_TRUE(result.candidatesTitles.empty());

    const auto state = f.state();
    EXPECT_EQ(state.pages.at("лиса").newEntries, 10);
    EXPECT_EQ(state.pages.at("белка").newEntries, 9);
    ASSERT_EQ(state.pending.grown.size(), 1);
    EXPECT_EQ(state.pending.grown.first().newEntries, 10);

    const auto tail = page_lifecycle::renderListTail(state.pending);
    EXPECT_TRUE(tail.contains("[[Лиса]]"));
    EXPECT_TRUE(tail.contains("10"));
}

TEST(PageLifecycleUnit, RewrittenPageCountsFromZero) {
    Fixture f("pages_lifecycle_rewrite_diary");
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Соседка сверху." });
    for (int i = 0; i < 10; ++i) {
        f.saveEntry(BASE + i * 100, "Лиса пришла номер {} [[Лиса]]"_format(i));
    }
    f.onChat = namingByBody({ { "Лиса пришла", "" } });

    const auto first = f.pass();
    ASSERT_EQ(first.grownTitles.size(), 1);

    // she rewrites the page: the count starts from zero (the mtime is compared with a one-second granularity)
    std::this_thread::sleep_for(1100ms);
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Соседка сверху, переписала." });
    const auto second = f.pass();
    EXPECT_TRUE(second.grownTitles.empty());
    EXPECT_EQ(f.state().pages.at("лиса").newEntries, 0);
}

TEST(PageLifecycleUnit, NewOverviewRequiresReadSourcesAndSurvivesRejectedDraft) {
    MaintenanceJournalGuard guard("pages_overview.jsonl");
    Fixture f("pages_overview_diary");
    f.saveEntry(BASE, "Лиса собрала телескоп в обсерватории.");
    f.saveEntry(BASE + 1, "Лиса измерила орбиту кометы в воскресенье.");
    f.saveEntry(BASE + 2, "Лиса построила карту созвездий во вторник и уточнила дату сборки телескопа.");
    auto state = f.state();
    auto& candidate = state.names["лиса"];
    candidate.spellings << "Лиса";
    candidate.spellingCounts << 3;
    for (const auto& entry : f.diary.list()) {
        state.scanned << entry.fileStemOrId();
        candidate.entries << entry.fileStemOrId();
    }
    page_lifecycle::saveState(f.diaryDir, state);
    const auto call = [](AString id, AString name, AJson::Object args) {
        return IOpenAIChat::Message::ToolCall {
            .id = std::move(id), .type = "function",
            .function = { .name = std::move(name), .arguments = AJson::toString(AJson(std::move(args))) },
        };
    };
    const auto answer = [](AVector<IOpenAIChat::Message::ToolCall> calls) {
        auto streaming = makeStreamingResponse({});
        auto response = *streaming->response;
        response.choices.first().message.tool_calls = std::move(calls);
        response.choices.first().finish_reason = "tool_calls";
        streaming->response.raw = std::move(response);
        return streaming;
    };
    const auto article = [&](AString id) {
        return call(std::move(id), "write_overview", {
            { "page", "pages/Лиса" }, { "revision", "new" },
            { "body", "Лиса собрала телескоп и измерила орбиту кометы." },
            { "sources", AJson::Array { "{}"_format(BASE), "{}"_format(BASE + 1) } },
        });
    };
    EXPECT_CALL(*f.openAI, chatStreaming)
        .WillOnce([&](auto, auto) { return answer({ article("unread") }); })
        .WillOnce([&](auto, auto messages) {
            EXPECT_TRUE(messages.last().content.contains("read_original_source"));
            return makeStreamingResponse({});
        })
        .WillOnce([&](auto, auto) {
            return answer({ call("first", "diary_read", { { "note", "{}"_format(BASE) } }),
                            call("second", "diary_read", { { "note", "{}"_format(BASE + 1) } }) });
        })
        .WillOnce([&](auto, auto) { return answer({ article("verified") }); });
    EXPECT_EQ(f.pass({ .draftWithOrganizer = true }).draftsPending, 1);
    EXPECT_TRUE(f.diary.pages().list().empty());
    EXPECT_TRUE(f.state().names.contains("лиса"));
    ASSERT_EQ(f.pass({ .draftWithOrganizer = true }).pagesCreated, 1);
    const auto page = f.diary.pages().list().first();
    EXPECT_TRUE(page.note.startsWith("Лиса собрала телескоп"));
    EXPECT_EQ(Diary::foldedLinkTargets(page.note).size(), 2);
    EXPECT_EQ(f.state().pages.at("лиса").ownedBodyFp, page_lifecycle::bodyFingerprint(page.note));
    EXPECT_EQ(f.pass({ .draftWithOrganizer = true }).requests, 0);

    const auto write = [&](AString id, AString body, bool citeOld = false) {
        AJson::Array sources { "{}"_format(BASE + 2) };
        if (citeOld) {
            sources << "{}"_format(BASE);
        }
        return call(std::move(id), "write_overview", {
            { "page", "pages/Лиса" }, { "revision", page.revision }, { "body", std::move(body) },
            { "sources", std::move(sources) },
        });
    };
    const auto withUpdate = page.note + "\nЛиса также построила карту созвездий.\n\n"
        "> [!update] [[{}]]\n> Лиса уточнила дату сборки телескопа. [[{}]]"_format(BASE, BASE + 2);
    EXPECT_CALL(*f.openAI, chatStreaming)
        .WillOnce([&](auto, auto) {
            return answer({ call("page", "diary_read", { { "note", "pages/Лиса" } }),
                            call("third", "diary_read", { { "note", "{}"_format(BASE + 2) } }) });
        })
        .WillOnce([&](auto, auto) {
            return answer({ write("lost", "Лиса построила карту созвездий.") });
        })
        .WillOnce([&](auto, auto messages) {
            EXPECT_TRUE(messages.last().content.contains("preserve_existing_link"));
            return answer({ write("uncited", withUpdate) });
        })
        .WillOnce([&](auto, auto messages) {
            EXPECT_TRUE(messages.last().content.contains("read_and_cite_both_sides_of_update"));
            return answer({ call("old", "diary_read", { { "note", "{}"_format(BASE) } }),
                            write("full", withUpdate, true) });
        });
    const auto update = util::await_synchronously(diary_organizer::run(f.diary, {
        .openAI = f.openAI, .apply = true, .titles = { "Лиса" },
    }));
    ASSERT_TRUE(update.completed);
    EXPECT_EQ(update.rejected, 2);
    EXPECT_EQ(update.updatedTitles, AStringVector({ "Лиса" }));
    const auto updated = f.diary.pages().list().first();
    EXPECT_TRUE(updated.note.contains("карту созвездий"));
    EXPECT_EQ(memory_updates::parseClarifications(f.diary, updated.note).items.size(), 1);
    EXPECT_EQ(Diary::foldedLinkTargets(updated.note).size(), 3);
}

TEST(PageLifecycleUnit, OrganizerReusesToolMessagesAndPublishesOnlyReadCitations) {
    MaintenanceJournalGuard guard("pages_organizer_tools.jsonl");
    Fixture f("pages_organizer_tools_diary");
    const AString fact = "Лиса установила латунную оправу на телескоп в воскресенье.";
    const AString source = "{}"_format(BASE);
    f.saveEntry(BASE, fact);
    const auto sourceName = f.diary.list().front().fileStemOrId();
    const auto sourcePath = f.diaryDir / (sourceName + ".md");
    const auto original = AByteBuffer::fromStream(AFileInputStream(sourcePath));
    f.diary.pages().save(Pages::Page { .title = "Лиса", .properties = { { .key = "id", .value = "73" } },
                                      .note = "Короткий обзор.\n\n## See also\n- [[Сова]]" });
    const auto page = f.diary.pages().list().first();
    auto state = f.state();
    state.scanned << sourceName;
    state.pages["лиса"] = { .title = page.title, .ownedBodyFp = page_lifecycle::bodyFingerprint(page.note) };
    page_lifecycle::saveState(f.diaryDir, state);

    const auto call = [](AString id, AString name, AJson::Object arguments) {
        return IOpenAIChat::Message::ToolCall {
            .id = std::move(id), .type = "function",
            .function = { .name = std::move(name), .arguments = AJson::toString(AJson(std::move(arguments))) },
        };
    };
    const auto propose = [&](AString id, AString target, AString revision, AString quote) {
        return call(std::move(id), "propose_updates", { { "page", std::move(target) },
                    { "revision", std::move(revision) }, { "source", source }, { "quote", std::move(quote) } });
    };
    const auto answer = [](AVector<IOpenAIChat::Message::ToolCall> calls, AString reasoning = {}, int tokens = 0) {
        auto streaming = makeStreamingResponse({});
        auto response = *streaming->response;
        response.usage.total_tokens = tokens;
        response.choices.first().message.reasoning = std::move(reasoning);
        response.choices.first().message.tool_calls = std::move(calls);
        if (!response.choices.first().message.tool_calls.empty()) {
            response.choices.first().finish_reason = "tool_calls";
        }
        streaming->response.raw = std::move(response);
        return streaming;
    };

    {
        testing::InSequence order;
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params params, IOpenAIChat::Session messages) {
            EXPECT_EQ(params.tools.asArray().size(), 5);
            EXPECT_EQ(messages.size(), 1);
            return answer({ call("list", "list_new", {}), call("page", "diary_read", { { "note", "pages/Лиса" } }),
                            call("entry", "diary_read", { { "note", "./" + sourceName } }) },
                          "Look up the source.", 25'000);
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_EQ(messages.at(1).reasoning, "Look up the source.");
            EXPECT_EQ(messages.at(1).tool_calls.size(), 3);
            EXPECT_EQ(messages.at(4).tool_call_id, "entry");
            EXPECT_TRUE(messages.at(4).content.contains(fact));
            return answer({ propose("foreign", "pages/Сова", page.revision, fact),
                            propose("stale", "pages/Лиса", "old-revision", fact),
                            propose("invented", "pages/Лиса", page.revision, "Лиса получила телескоп в подарок."),
                            propose("accepted", "pages/Лиса", page.revision, fact) });
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.at(6).content.contains("page_outside_scope"));
            EXPECT_TRUE(messages.at(7).content.contains("unread_or_stale_revision"));
            EXPECT_TRUE(messages.at(8).content.contains("quote_not_in_read_source"));
            EXPECT_EQ(messages.at(9).tool_call_id, "accepted");
            EXPECT_TRUE(AJson::fromString(messages.at(9).content)["accepted"].asBool());
            return answer({});
        });
    }
    auto& organizerEnabled = const_cast<Config&>(config()).diaryPageOrganizer;
    const auto previous = std::exchange(organizerEnabled, true);
    AUI_DEFER { organizerEnabled = previous; };
    const auto result = util::await_synchronously(sleep_consolidation::consolidateDiary(
        f.diary, f.openAI, { .id = "organizer-test", .trigger = "sleep" }));
    EXPECT_EQ(result.memory.rebuiltPages, AStringVector({ "Лиса" }));
    const auto summary = findEvent(guard.file, "organizer.done");
    ASSERT_TRUE(summary.hasValue());
    EXPECT_EQ((*summary)["accepted"].asInt(), 1);
    EXPECT_EQ((*summary)["rejected"].asInt(), 3);
    EXPECT_EQ((*summary)["citations_written"].asInt(), 1);
    EXPECT_EQ((*summary)["tokens"].asInt(), 25'000);
    EXPECT_EQ((*summary)["stopped_by"].asString(), "complete");
    const auto text = f.pageFileText("Лиса");
    EXPECT_TRUE(text.contains("## Details\n- {} ([[{}]])"_format(fact, sourceName))) << text;
    EXPECT_TRUE(text.contains("## See also\n- [[Сова]]"));
    EXPECT_EQ(f.diary.pages().list().first().id().valueOr(0), 73);
    EXPECT_EQ(AByteBuffer::fromStream(AFileInputStream(sourcePath)), original);
    EXPECT_EQ(eventsOf(guard.file, "organizer.tool").size(), 7);
}

TEST(PageLifecycleUnit, OrganizerMovesAnOversizedPageWithNativeTools) {
    MaintenanceJournalGuard guard("page_structure_tools.jsonl");
    Fixture f("page_structure_tools_diary");
    const AString profile = "Ira studies optics. " + AString(std::string(4'530, 'x'));
    const AString early = "First event [[Original A]]. " + AString(std::string(2'800, 'a'));
    const AString late = "Second event [[Original B]]. " + AString(std::string(2'800, 'b'));
    f.diary.pages().save({ .title = "Ira", .properties = { { .key = "id", .value = "73" } },
                          .note = profile + "\n\n## See also\n- [[Optics]]\n\n" + early + "\n\n" + late +
                                  "\n\n## See also\n- [[Laboratory]]" });
    const auto revision = f.diary.pages().list().first().revision;
    f.diary.pages().save({ .title = "Full notes", .properties = { { .key = "diary_structure", .value = "detail" } },
                           .note = AString(std::string(4'300, 'x')) });
    const auto fullNotesBefore = f.pageFileText("Full notes");
    const auto call = [](AString id, AString name, AJson::Object args) {
        return IOpenAIChat::Message::ToolCall {
            .id = std::move(id),
            .type = "function",
            .function = { .name = std::move(name), .arguments = AJson::toString(AJson(std::move(args))) },
        };
    };
    const auto answer = [](AVector<IOpenAIChat::Message::ToolCall> calls, int tokens = 0) {
        auto streaming = makeStreamingResponse({});
        auto response = *streaming->response;
        response.usage.total_tokens = tokens;
        auto& choice = response.choices.first();
        choice.message.tool_calls = std::move(calls);
        choice.finish_reason = "tool_calls";
        streaming->response.raw = std::move(response);
        return streaming;
    };
    const auto propose = [&](AString title, AString blocks, AString summary, AJson topicSummary) {
        const auto id = "move-" + title + (topicSummary.isNull() ? "" : "-topic");
        return call(id, "move_blocks", { { "page", "pages/Ira" }, { "revision", revision },
            { "title", std::move(title) }, { "topic", "Discussion in December" }, { "period", "2026" },
            { "summary", std::move(summary) }, { "topic_summary", std::move(topicSummary) },
            { "blocks", std::move(blocks) } });
    };
    const auto finish = [&](AString id) {
        return call(std::move(id), "finish_structure", { { "page", "pages/Ira" }, { "revision", revision },
            { "introduction", "Ira studies optics and works in a shared laboratory." } });
    };
    {
        testing::InSequence order;
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.last().content.contains("pages/Ira"));
            return answer({ call("read", "diary_read", { { "note", "pages/Ira" } }) }, 51'000);
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.last().content.contains("Blocks 1-5 of 5."));
            return answer({ propose("Full notes", "3", "The argument starts.", nullptr) });
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.last().content.contains("detail-over-budget: Full notes"));
            return answer({ propose("Discussion - beginning", "3", "The argument starts.", nullptr),
                            propose("Discussion - resolution", "4", "The compromise is tested.", nullptr),
                            finish("finish-missing-summary") });
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.last().content.contains("missing-topic-summary: Discussion in December"));
            return answer({ propose("Discussion - resolution", "4", "The compromise is tested.",
                                    "Ira and Eve argued over access to the lab and reached a partial compromise."),
                            finish("finish") });
        });
    }
    const diary_organizer::Options options { .openAI = f.openAI, .session = { .id = "structure-test" },
                                            .apply = true, .scheduleStructures = true };
    const auto result = util::await_synchronously(diary_organizer::run(f.diary, options));
    EXPECT_EQ(result.stoppedBy, "complete");
    EXPECT_TRUE(result.completed);
    EXPECT_EQ(result.tokens, 51'000);
    EXPECT_EQ(result.updatedTitles, AStringVector({ "Ira" }));
    EXPECT_EQ(result.createdTitles.size(), 3);
    EXPECT_EQ(f.pageFileText("Full notes"), fullNotesBefore);
    const auto current = f.diary.pages().byId(73);
    ASSERT_TRUE(current.hasValue());
    EXPECT_TRUE(current->note.contains("## 2026\n- [[Discussion in December]] — "
                                       "Ira and Eve argued over access to the lab and reached a partial compromise."));
    EXPECT_TRUE(current->note.contains(profile));
    EXPECT_TRUE(current->note.startsWith("Ira studies optics and works in a shared laboratory."));
    EXPECT_GE(current->note.length(), 4'500);
    EXPECT_FALSE(current->note.contains(early));
    EXPECT_FALSE(current->note.contains("## See also"));
    EXPECT_TRUE(current->note.trim().endsWith("- [[Optics]]\n- [[Laboratory]]"));
    EXPECT_TRUE(f.pageFileText("Discussion - beginning").contains(early));
    EXPECT_TRUE(f.pageFileText("Discussion - resolution").contains(late));
    EXPECT_TRUE(f.pageFileText("Discussion in December").contains("[[Discussion - resolution]] — The compromise is tested."));

    const auto next = util::await_synchronously(diary_organizer::run(f.diary, options));
    EXPECT_EQ(next.stoppedBy, "no-work");
    EXPECT_TRUE(next.completed);
    EXPECT_EQ(next.requests, 0);
}

TEST(PageLifecycleUnit, OrganizerStopsRepeatsAndGivesOtherRevisionsATurn) {
    Fixture f("pages_organizer_progress_diary");
    f.diary.pages().save({ .title = "Large", .note = AString(std::string(4'900, 'a')) });
    f.diary.pages().save({ .title = "Other", .note = AString(std::string(4'650, 'b')) });
    const auto revision = f.diary.pages().list().first().revision;
    const auto reply = [](AString reason, AVector<IOpenAIChat::Message::ToolCall> calls = {}) {
        auto streaming = makeStreamingResponse({});
        auto response = *streaming->response;
        auto& choice = response.choices.first();
        choice.finish_reason = std::move(reason);
        choice.message.tool_calls = std::move(calls);
        streaming->response.raw = std::move(response);
        return streaming;
    };
    const auto finish = [&](AString id, AString args) {
        return reply("tool_calls", { { .id = std::move(id), .type = "function",
                                       .function = { .name = "finish_structure", .arguments = std::move(args) } } });
    };
    {
        testing::InSequence order;
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.front().content.contains("pages/Large"));
            return reply("tool_calls", { { .id = "read", .type = "function",
               .function = { .name = "diary_read", .arguments = R"({"note":"pages/Large"})" } } });
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session) {
            return finish("finish-1", R"({{"page":"pages/Large","revision":"{}"}})"_format(revision));
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.last().content.contains("missing-introduction"));
            return finish("finish-2", R"({{ "revision": "{}", "page": "pages/Large" }})"_format(revision));
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.front().content.contains("pages/Other"));
            return reply("length");
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session) {
            return reply("length");
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.front().content.contains("pages/Other"));
            return reply("length");
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session) {
            return reply("length");
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.front().content.contains("pages/Large"));
            return reply("length");
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session) {
            return reply("length");
        });
    }
    const diary_organizer::Options options { .openAI = f.openAI, .session = { .id = "repeat-test" },
                                            .apply = true, .scheduleStructures = true };
    const auto first = util::await_synchronously(diary_organizer::run(f.diary, options));
    EXPECT_EQ(first.stoppedBy, "no-progress");
    EXPECT_EQ(first.requests, 3);
    EXPECT_EQ(first.toolCalls, 2);
    EXPECT_FALSE(first.completed);
    const auto second = util::await_synchronously(diary_organizer::run(f.diary, options));
    EXPECT_EQ(second.stoppedBy, "no-progress");
    EXPECT_EQ(second.requests, 2);
    f.diary.pages().save({ .title = "Other", .note = AString(std::string(4'650, 'c')) });
    const auto edited = util::await_synchronously(diary_organizer::run(f.diary, options));
    EXPECT_EQ(edited.stoppedBy, "no-progress");
    EXPECT_EQ(edited.requests, 2);
    const auto retried = util::await_synchronously(diary_organizer::run(f.diary, options));
    EXPECT_EQ(retried.stoppedBy, "no-progress");
    EXPECT_EQ(retried.requests, 2);
}

TEST(PageLifecycleUnit, OrganizerRepairsAShortCompletedPageThatHasOnlyLinks) {
    Fixture f("pages_organizer_missing_intro_diary");
    f.saveEntry(BASE, "Ira maintains optical instruments at the observatory.");
    const auto source = f.diary.list().front().fileStemOrId();
    f.diary.pages().save({ .title = "Ira", .note = "## Events\n- [[Observatory]]\n\n[[Original note]]" });
    const auto revision = f.diary.pages().list().first().revision;
    const auto path = f.diaryDir / ".kuni" / "structure_attempts.json";
    path.parent().makeDirs();
    AFileOutputStream(path) << R"({{"Ira":{{"revision":"{}","order":1,"completed":true}}}})"_format(revision);
    const auto toolReply = [](AString name, AJson::Object args) {
        auto streaming = makeStreamingResponse({});
        auto response = *streaming->response;
        auto& choice = response.choices.first();
        choice.finish_reason = "tool_calls";
        choice.message.tool_calls << IOpenAIChat::Message::ToolCall {
            .id = name, .type = "function",
            .function = { .name = name, .arguments = AJson::toString(AJson(std::move(args))) },
        };
        streaming->response.raw = std::move(response);
        return streaming;
    };
    {
        testing::InSequence order;
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.front().content.contains("pages/Ira"));
            EXPECT_FALSE(AJson::toString(params.tools).contains("\"move_blocks\""));
            EXPECT_EQ(params.reasoningEffort.valueOr(""), "off");
            return toolReply("diary_read", { { "note", "pages/Ira" } });
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.last().content.contains("no short prose introduction"));
            return toolReply("finish_structure", { { "page", "pages/Ira" }, { "revision", revision },
                { "introduction", "Ira maintains optical instruments at the observatory ([[Original note]])." } });
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.last().content.contains("introduction-needs-source"));
            return toolReply("diary_read", { { "note", "./" + source } });
        });
        EXPECT_CALL(*f.openAI, chatStreaming).WillOnce([&](IOpenAIChat::Params, IOpenAIChat::Session messages) {
            EXPECT_TRUE(messages.last().content.contains("Ira maintains optical instruments at the observatory."));
            return toolReply("finish_structure", { { "page", "pages/Ira" }, { "revision", revision },
                { "introduction", "Ira maintains optical instruments at the observatory ([[{}]])."_format(source) } });
        });
    }
    const diary_organizer::Options options { .openAI = f.openAI, .session = { .id = "repair-intro" },
                                            .apply = true, .scheduleStructures = true };
    const auto result = util::await_synchronously(diary_organizer::run(f.diary, options));
    ASSERT_TRUE(result.completed);
    EXPECT_EQ(result.updatedTitles, AStringVector({ "Ira" }));
    const auto repaired = f.diary.pages().list();
    ASSERT_EQ(repaired.size(), 1);
    const auto& page = repaired.front();
    EXPECT_TRUE(page.note.startsWith("Ira maintains optical instruments"));
    EXPECT_TRUE(page.note.contains("## Events\n- [[Observatory]]"));
    EXPECT_TRUE(page.note.trim().endsWith("[[Original note]]"));
    EXPECT_EQ(util::await_synchronously(diary_organizer::run(f.diary, options)).stoppedBy, "no-work");
}

// ---------------------------------------------------------------- the list and its windows

TEST(PageLifecycleUnit, ListHoldsFivePerKindAndRespectsCooldowns) {
    Fixture f("pages_lifecycle_list_diary");
    const AStringVector names = { "Незнакомец", "Белка", "Волк", "Ёж", "Крот", "Сова" };
    int id = 0;
    for (const auto& name : names) {
        f.saveEntry(BASE + (id++) * 100, "{} встретился мне утром первый раз"_format(name));
        f.saveEntry(BASE + (id++) * 100, "{} встретился мне вечером второй раз"_format(name));
    }
    f.onChat = namingByBody(
        { { "Незнакомец", "Незнакомец" },
          { "Белка", "Белка" },
          { "Волк", "Волк" },
          { "Ёж", "Ёж" },
          { "Крот", "Крот" },
          { "Сова", "Сова" } });

    const auto first = f.pass();

    // six candidates of two entries each: five go out (most recent first), the sixth waits
    ASSERT_EQ(first.candidatesTitles.size(), 5);
    EXPECT_FALSE(first.candidatesTitles.contains("Незнакомец"));   // the oldest pair loses
    const auto listedAt = f.state().names.at("белка").lastListed;

    // the same day: the ones she already heard from stay quiet, and the waiting sixth takes the freed slot
    f.saveEntry(BASE + 9'900, "пустая запись без имён");
    const auto second = f.pass();
    ASSERT_EQ(second.candidatesTitles.size(), 1);
    EXPECT_EQ(second.candidatesTitles.first(), "Незнакомец");
    EXPECT_EQ(f.state().pending.candidates.size(), 1);   // the newer list replaced the undelivered one
    EXPECT_EQ(f.state().names.at("белка").lastListed, listedAt);

    // eight days later the candidates are due again
    f.onChat = namingByBody({ { "Незнакомец", "Незнакомец" }, { "Белка", "Белка" } });
    auto options = page_lifecycle::PassOptions {};
    options.now = NOW + 8 * 86'400;
    const auto third = f.pass(options);
    ASSERT_EQ(third.candidatesTitles.size(), 5);
    EXPECT_EQ(f.state().names.at("белка").lastListed, options.now.value());
}

TEST(PageLifecycleUnit, PendingListReplacedByNewerOne) {
    Fixture f("pages_lifecycle_replace_diary");
    f.saveEntry(BASE + 0, "Белка собирала орехи на балконе");
    f.saveEntry(BASE + 100, "Белка снова была на балконе, наглая");
    f.saveEntry(BASE + 200, "Незнакомец написал мне первым, странный разговор");
    f.onChat = namingByBody({ { "Белка", "Белка" }, { "Незнакомец", "Незнакомец" } });

    f.pass();
    ASSERT_EQ(f.state().pending.candidates.size(), 2);

    // the sleep comes before she dumped: the newer list replaces the undelivered one
    f.saveEntry(BASE + 300, "Волк выл на луну всю ночь");
    f.saveEntry(BASE + 400, "Волк выл на луну и утром");
    f.onChat = namingByBody({ { "Волк", "Волк" } });
    const auto second = f.pass();
    ASSERT_EQ(second.candidatesTitles.size(), 1);
    EXPECT_EQ(second.candidatesTitles.first(), "Волк");   // two entries beat the two one-entry names
    ASSERT_EQ(f.state().pending.candidates.size(), 1);
    EXPECT_EQ(f.state().pending.candidates.first().name, "Волк");
}

// ---------------------------------------------------------------- the dump tail

TEST(PageLifecycleUnit, DumpCarriesTheListAndJournalsWhatSheDid) {
    MaintenanceJournalGuard guard("pages_lifecycle_dump.jsonl");
    Fixture f("pages_lifecycle_dump_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.saveEntry(BASE + 300, "Незнакомец написал мне первым, странный разговор");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session& messages) -> AString {
        return messages.last().content.contains("Незнакомец") ? R"([{"name": "Незнакомец"}])" : R"([{"name": "Лиса"}])";
    };
    f.pass();
    ASSERT_EQ(f.state().pending.candidates.size(), 1);

    // she opens the next dump: the tail is handed over, delivered is journaled, the list stops being pending
    const auto tail = page_lifecycle::takeDumpTail(f.diary);
    EXPECT_FALSE(tail.prompt.empty());
    EXPECT_TRUE(tail.prompt.contains("Незнакомец"));
    ASSERT_EQ(tail.listedTitles.size(), 1);
    EXPECT_EQ(tail.listedTitles.first(), "Незнакомец");
    EXPECT_TRUE(f.state().pending.empty());
    auto delivered = findEvent(guard.file, "pages.list_delivered");
    ASSERT_TRUE(delivered.hasValue());
    EXPECT_EQ((*delivered)["candidates_titles"][0].asString(), "Незнакомец");

    // the dump itself: the prompt ends with the rendered tail; she writes the page — list_acted knows
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return "Page: Незнакомец\nНаписал мне первым, чем-то напоминает одного человека из чата. Пока не знаю, "
               "кто это, буду ждать следующих сообщений от него, потом решу, кто он такой вообще. [Лиса] "
               "говорила, что видела похожего в нашем подъезде.";
    };
    IOpenAIChat::Session context;
    context << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::USER, .content = "<message chat_id=\"1\">привет</message>"
    };
    const auto entries = util::await_synchronously(
        util::diarySaveEntries(f.diary, context, { .systemPrompt = "тест" }, ASet<std::int64_t> {}, tail));
    EXPECT_EQ(entries.size(), 0);   // the piece was a page, not an entry
    bool wroteStranger = false;
    for (const auto& page : f.diary.pages().list()) {
        wroteStranger |= page.title == "Незнакомец";
    }
    ASSERT_EQ(f.diary.pages().list().size(), 2);
    EXPECT_TRUE(wroteStranger);

    // a page she writes herself goes through the same linkify the digest builder uses: her speaker-style
    // [Лиса] becomes the link whole, no stray bracket is left behind
    const auto stranger = page_tools::findPage(f.diary.pages(), "Незнакомец");
    ASSERT_TRUE(stranger.hasValue());
    EXPECT_NE(stranger->note.find("[[Лиса]] говорила"), AString::NPOS) << "result = " << stranger->note;
    EXPECT_EQ(stranger->note.find("]]]"), AString::NPOS) << "result = " << stranger->note;

    const auto acted = eventsOf(guard.file, "pages.list_acted");
    ASSERT_EQ(acted.size(), 1);
    EXPECT_EQ(acted[0]["written_titles"][0].asString(), "Незнакомец");
    EXPECT_EQ(acted[0]["not_written_titles"].asArray().size(), 0);   // nothing she ignored
}

TEST(PageLifecycleUnit, WithoutAListThePromptStillExplainsTheWriteModes) {
    Fixture f("pages_lifecycle_prompt_diary");
    const auto before = prompts().diarySave + "\n\n" + prompts().pageWrites;

    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return "Обычный ответ, длиннее двадцати символов, чтобы сохраниться как запись.";
    };
    IOpenAIChat::Session context;
    context << IOpenAIChat::Message {
        .role = IOpenAIChat::Message::Role::USER, .content = "<message chat_id=\"1\">привет</message>"
    };
    util::await_synchronously(util::diarySaveEntries(f.diary, context, { .systemPrompt = "тест" }, ASet<std::int64_t> {}));

    // The usual dump rules apply even when there is no list from sleep.
    ASSERT_EQ(f.chatContexts.size(), 1);
    EXPECT_EQ(f.chatContexts[0].last().content, before);
    EXPECT_TRUE(f.chatContexts[0].last().content.contains("Mode: full-overwrite is destructive"));
}

TEST(PageLifecycleUnit, PageFeedbackRepairsWrongIdWithAReadCard) {
    Fixture f("pages_feedback_verified_diary");
    f.diary.pages().save({ .title = "Орбита (9000001001)",
                           .properties = { { .key = "ID", .value = "9000001001" } }, .note = "Existing memory." });
    const auto target = f.diary.pages().list().first();
    IOpenAIChat::Session context {
        { .role = IOpenAIChat::Message::Role::ASSISTANT,
          .tool_calls = { { .id = "read-page", .type = "function",
                           .function = { .name = "diary_read", .arguments = "{}" } } } },
        { .role = IOpenAIChat::Message::Role::TOOL, .content = page_tools::renderPageFull(f.diary, target),
          .tool_call_id = "read-page" },
        { .role = IOpenAIChat::Message::Role::USER,
          .content = "<message sender=\"Орбита\" sender_id=\"9000001001\" chat_id=\"9000001001\">"
                     "My workshop opens at nine. Please save that to my page.</message>" },
        { .role = IOpenAIChat::Message::Role::USER,
          .content = "Then a different chat opened. The current chat is Meridian, chat ID 9000002002." },
    };
    f.onChat = [&](const IOpenAIChat::Params&, const IOpenAIChat::Session& messages) -> AString {
        if (f.requests == 1) {
            return "Page: Орбита\nMode: append\nID: 9000002002\n\nThe workshop opens at nine.";
        }
        EXPECT_EQ(f.diary.pages().byId(9'000'001'001)->note, target.note);
        EXPECT_EQ(page_drafts::pending(f.diary).size(), 1);
        EXPECT_TRUE(messages.last().content.contains("page-id-mismatch"));
        EXPECT_TRUE(messages.last().content.contains("9000002002"));
        EXPECT_TRUE(messages.last().content.contains("verified_page"));
        EXPECT_TRUE(messages.last().content.contains("9000001001"));
        return R"([{"draft":"1","decision":"retry","id":"9000001001"}])";
    };
    util::await_synchronously(util::diarySaveEntries(f.diary, context, {}, { 9'000'001'001, 9'000'002'002 }));
    EXPECT_EQ(f.requests, 2);
    EXPECT_TRUE(f.diary.pages().byId(9'000'001'001)->note.contains("The workshop opens at nine."));
    EXPECT_FALSE(f.diary.pages().byId(9'000'002'002));
    EXPECT_TRUE(page_drafts::pending(f.diary).empty());
}

TEST(PageLifecycleUnit, PageFeedbackKeepsTheDraftWhenTheIdHasNoReadProof) {
    Fixture f("pages_feedback_unverified_diary");
    f.diary.pages().save({ .title = "Орбита (9000001001)",
                           .properties = { { .key = "ID", .value = "9000001001" } }, .note = "Existing memory." });
    const auto target = f.diary.pages().list().first();
    const AString piece = "Page: Орбита\nMode: append\nID: 9000002002\n\nThe workshop opens at nine.";
    IOpenAIChat::Session context {
        { .role = IOpenAIChat::Message::Role::USER,
          .content = "The open chat is Meridian, chat ID 9000002002. There is also a page for Orbita." },
    };
    f.onChat = [&](const IOpenAIChat::Params&, const IOpenAIChat::Session& messages) -> AString {
        if (f.requests == 1) {
            return piece;
        }
        EXPECT_TRUE(messages.last().content.contains("page-id-mismatch"));
        EXPECT_FALSE(messages.last().content.contains("9000001001"));
        return R"([{"draft":"1","decision":"retry","id":"9000001001"}])";
    };
    util::await_synchronously(util::diarySaveEntries(f.diary, context, {}, { 9'000'002'002 }));
    EXPECT_EQ(f.requests, 2);
    Diary reopened({ .diaryDir = f.diaryDir, .openAI = f.openAI });
    EXPECT_EQ(reopened.pages().byId(9'000'001'001)->revision, target.revision);
    EXPECT_FALSE(reopened.pages().byId(9'000'002'002));
    EXPECT_TRUE(reopened.list().empty());
    const auto pending = page_drafts::pending(reopened);
    ASSERT_EQ(pending.size(), 1);
    EXPECT_EQ(pending.first().text, piece);
    EXPECT_EQ(pending.first().reason, "page-id-mismatch");
}

TEST(PageLifecycleUnit, TemporaryPageWriteFailureCanBeRetriedWithoutAChatRequest) {
    Fixture f("pages_feedback_io_diary");
    const auto target = f.diary.pages().directory() / "Clockwork.md";
    target.makeDirs();
    util::await_synchronously(util::diarySaveEntries(f.diary, "Page: Clockwork\n\nThe workshop opens at nine."));
    const auto pending = page_drafts::pending(f.diary);
    ASSERT_EQ(pending.size(), 1);
    ASSERT_EQ(pending.first().reason, "write-failed");
    target.removeFileRecursive();
    Diary reopened({ .diaryDir = f.diaryDir, .openAI = f.openAI });
    page_drafts::retryWrites(reopened);
    EXPECT_TRUE(page_drafts::pending(reopened).empty());
    ASSERT_EQ(reopened.pages().list().size(), 1);
    EXPECT_EQ(reopened.pages().list().first().note, "The workshop opens at nine.");
    EXPECT_EQ(f.requests, 0);
}

TEST(PageLifecycleUnit, PageFeedbackDistinguishesStorageFailureFromDamagedContext) {
    Fixture f("pages_feedback_storage_diary");
    const auto hidden = f.diaryDir / ".kuni";
    hidden.makeDirs();
    AFileOutputStream(hidden / "page_drafts") << AString("Block creation of the draft directory.");
    try {
        util::await_synchronously(util::diarySaveEntries(f.diary, "Page: Clockwork\n\nThe workshop opens at nine."));
        FAIL() << "The dump must fail when the draft cannot be retained.";
    } catch (const AException& e) {
        EXPECT_FALSE(e.getMessage().lowercase().contains("json"));
    }
    EXPECT_TRUE(f.diary.pages().list().empty());
}

TEST(PageLifecycleUnit, DiarySaveSeedAsksForSeeAlso) {
    // the <pages> rule: a page she writes in a dump ends with `## See also` citing what it was drawn from.
    // Pinned against the seed, not the runtime file: prompts are data, and a runtime file may have diverged on
    // purpose (the seeds are one-time only).
    const auto seed = Prompts::diarySaveSeed();
    EXPECT_NE(seed.find("<pages>"), AStringView::NPOS);
    EXPECT_NE(seed.find("## See also"), AStringView::NPOS);
}

// ---------------------------------------------------------------- the refresh (page_view over the pyramid)

// A page whose body names its own title stays harness-owned: the pyramid builder links its digest texts, so a
// unit of a created page can carry [[<page title>]] — a link to the page itself — or name it in plain words.
// The fingerprint recorded at creation and at every rebuild is the fingerprint of exactly the bytes the file
// holds (recorded from the written file, not from the in-memory note), so the refresh treats the page as
// harness-owned however much it self-references.
TEST(PageLifecycleUnit, SelfNamingPageStaysHarnessOwned) {
    MaintenanceJournalGuard guard("pages_lifecycle_self_naming.jsonl");
    Fixture f("pages_lifecycle_self_naming_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.saveEntry(BASE + 300, "Белка собирала орехи на балконе");
    f.saveEntry(BASE + 400, "Белка ругалась с голубями");
    f.saveEntry(BASE + 500, "Голуби убежали, осталась Белка");
    // the pyramid already stands: a digest naming Лиса whose unit carries [[Лиса]] — the page names itself with
    // a link — and a digest naming Белка in plain words, without one
    f.saveDigest("digest-L4-0001 Верх", "# Верх\n- Лиса — соседка сверху, [[Лиса]] шалит\n\n## Sources\n- [[2000000000]]\n");
    f.saveDigest("digest-L4-0002 Ещё", "# Ещё\n- Белка кормила голубей с балкона\n\n## Sources\n- [[2000000300]]\n");
    f.onChat = namingByBody({ { "Лиса", "Лиса" }, { "Белка", "Белка" } });
    f.pass();
    ASSERT_EQ(f.state().pages.size(), 2);
    EXPECT_NE(f.pageFileText("Лиса").find("[[Лиса]] шалит"), AString::NPOS);         // names itself with the link
    EXPECT_NE(f.pageFileText("Белка").find("Белка кормила голубей"), AString::NPOS);   // names itself without one
    EXPECT_FALSE(f.state().pages.at("лиса").ownedBodyFp.empty());
    EXPECT_FALSE(f.state().pages.at("белка").ownedBodyFp.empty());

    // the digest set changes for both: the refresh must rebuild both owned pages, not fence them off as
    // hand-edited or hand-made
    f.saveDigest("digest-L4-0003 Третий", "# Третий\n- Лиса и Белка снова видны в парке\n\n## Sources\n- [[2000000100]]\n");
    const auto result = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    ASSERT_EQ(result.rebuilt, 2) << "both self-naming pages must stay harness-owned";

    // the rebuilt bodies name themselves again: the rebuild's fingerprints are the fingerprints of the files as
    // written, or the next night would classify the pages hand-edited
    const auto lisaRebuilt = f.pageFileText("Лиса");
    const auto belkaRebuilt = f.pageFileText("Белка");
    f.saveDigest("digest-L4-0004 Четвёртый", "# Четвёртый\n- Лиса и Белка видны снова и снова\n\n## Sources\n- [[2000000200]]\n");
    const auto result2 = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    ASSERT_EQ(result2.rebuilt, 2) << "the rebuilt pages must stay harness-owned after another digest set change";
    EXPECT_NE(f.pageFileText("Лиса"), lisaRebuilt);       // the second rebuild wrote its own units
    EXPECT_NE(f.pageFileText("Белка"), belkaRebuilt);

    // the same digests again: the trigger does not fire, nothing is hand-edited about it
    const auto third = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    EXPECT_EQ(third.rebuilt, 0);
    auto unchanged = findEvent(guard.file, "page.rebuild");
    ASSERT_TRUE(unchanged.hasValue());
    EXPECT_EQ((*unchanged)["reason"].asString(), "digest-set-unchanged");
}

// The pass says how many extractions failed: a supervisor must not read `done` as "everything extracted" — the
// failed entries carry no extraction and wait for the next pass (and are given up after three failed passes).
TEST(PageLifecycleUnit, PassReportsExtractionFailures) {
    MaintenanceJournalGuard guard("pages_lifecycle_extraction_failures.jsonl");
    Fixture f("pages_lifecycle_extraction_failures_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    // the middle entry's extraction request fails; the other two answer. The prompt carries the body, and the
    // body of this one entry names it (the note name does not: the save assigns the timestamped file name).
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        EXPECT_TRUE(isExtractionPrompt(params)) << "unexpected request: not an extraction";
        if (messages.last().content.contains("рисует акварелью")) {
            throw AException("endpoint gone");
        }
        return R"([{"name": "Лиса"}])";
    };
    const auto result = f.pass();
    EXPECT_EQ(result.requests, 4);   // the failed entry costs two requests: a transport failure is retried once
    EXPECT_EQ(result.extractionFailures, 1);
    EXPECT_EQ(result.entriesLeft, 1);   // the failed entry waits for the next pass
    EXPECT_FALSE(result.stoppedByFailures);   // one failure does not stop the pass: the outcome stays done
    EXPECT_EQ(result.pagesCreated, 0);   // two extractions name Лиса twice: one entry short of a page

    auto event = findEvent(guard.file, "pages.pass");
    ASSERT_TRUE(event.hasValue());
    EXPECT_EQ((*event)["extraction_failures"].asInt(), 1);
    EXPECT_EQ((*event)["entries_left"].asInt(), 1);
}

// The ownership record is filed under the fold of the page's own title — the key the growth counting and the
// refresh look records up by — not under the fold of the model-returned name. The model may name the entity
// with a fold-distinct short form whose more frequent also spelling wins the title; the model-given spelling
// stays as data (the page's alias), and nothing is lost when the two folds differ.
TEST(PageLifecycleUnit, RecordFiledUnderTheTitleFold) {
    MaintenanceJournalGuard guard("pages_lifecycle_title_fold.jsonl");
    Fixture f("pages_lifecycle_title_fold_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    // the model names the entity «Киса» every time and offers «Лиса» twice per answer: the most frequent
    // spelling — the title — folds differently from the model-given name
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return R"([{"name": "Киса", "also": ["Лиса", "Лиса"]}])";
    };
    f.pass();

    // the page is the winning spelling, and the record is filed under the title's fold
    const auto pages = f.state().pages;
    ASSERT_EQ(pages.size(), 1);
    EXPECT_TRUE(pages.contains("лиса")) << "the record must sit under the title's fold";
    EXPECT_FALSE(pages.contains("киса")) << "not under the model-given name's fold";
    EXPECT_EQ(pages.at("лиса").title, "Лиса");
    EXPECT_FALSE(pages.at("лиса").ownedBodyFp.empty());
    // the model-given spelling stays as data: the page's alias
    EXPECT_TRUE(f.diary.pages().list().front().aliases.contains("Киса"));

    // growth counting finds the record under the title's fold: a newer entry that names her counts
    f.saveEntry(BASE + 300, "Лиса снова гуляла, теперь с Белкой");
    f.pass();
    EXPECT_GT(f.state().pages.at("лиса").newEntries, 0);

    // a refresh reports the page owned: the digest set changed, so the dry run would rebuild it
    f.saveDigest("digest-L4-0001 Верх", "# Верх\n- Лиса — соседка сверху\n\n## Sources\n- [[2000000000]]\n");
    const auto dry = f.refresh(page_lifecycle::RefreshOptions { .all = true });
    EXPECT_EQ(dry.wouldRebuild, 1);
    EXPECT_EQ(dry.rebuilt, 0);

    // and the rebuild follows
    const auto applied = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    EXPECT_EQ(applied.rebuilt, 1);
}

// A page without a record counts as hand-made — and the refresh never mints a record by looking: a refresh
// with --apply over a hand-made page skips it and leaves no record behind (a phantom record a minted lookup
// produced made a real page hand-made forever).
TEST(PageLifecycleUnit, RefreshMintsNoRecordForHandMadePage) {
    MaintenanceJournalGuard guard("pages_lifecycle_no_mint.jsonl");
    Fixture f("pages_lifecycle_no_mint_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = namingByBody({ { "Лиса", "Лиса" } });
    f.pass();
    // a page the harness has not written: no record in the state
    f.diary.pages().save(Pages::Page { .title = "Белка", .note = "Воровала корм с балкона." });
    ASSERT_FALSE(f.state().pages.contains("белка"));

    const auto result = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    EXPECT_EQ(result.rebuilt, 0);
    // the hand-made skip is journaled for Белка (the digest-set-unchanged one is Лиса's)
    const auto rebuilds = eventsOf(guard.file, "page.rebuild");
    ASSERT_EQ(rebuilds.size(), 2);
    const auto handMade = std::find_if(rebuilds.begin(), rebuilds.end(), [](const AJson& e) {
        return e["reason"].asString() == "hand-made";
    });
    ASSERT_TRUE(handMade != rebuilds.end());
    EXPECT_EQ((*handMade)["title"].asString(), "Белка");
    // no record was minted by looking, in memory or in the state file on disk
    EXPECT_FALSE(f.state().pages.contains("белка"));
    EXPECT_FALSE(page_lifecycle::readState(f.diaryDir).pages.contains("белка"));
}

// Records whose key is no page's own title fold are orphans (the rehearsal vault carried one): dropped on
// load, the journal says how many once.
TEST(PageLifecycleUnit, OrphanRecordDroppedOnLoad) {
    MaintenanceJournalGuard guard("pages_lifecycle_orphans.jsonl");
    Fixture f("pages_lifecycle_orphans_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = namingByBody({ { "Лиса", "Лиса" } });
    f.pass();
    // the orphan: a record under a key that is no page's own title fold
    auto state = f.state();
    state.pages["сирота"] = page_lifecycle::State::Page { .title = "Сирота", .mtime = 1 };
    page_lifecycle::saveState(f.diaryDir, state);
    ASSERT_TRUE(f.state().pages.contains("сирота"));

    const auto result = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    EXPECT_FALSE(f.state().pages.contains("сирота")) << "the orphan must be dropped on load";
    auto pruned = findEvent(guard.file, "pages.state_pruned");
    ASSERT_TRUE(pruned.hasValue());
    EXPECT_EQ((*pruned)["orphans_dropped"].asInt(), 1);
}

// The real shape: the model named the entity with a single capital letter that foldCodepoint cannot lowercase
// (outside A-Z and А-Я/Ё), and the entries' most frequent spelling — a handle — won the title. The record
// still lands under the title's fold.
TEST(PageLifecycleUnit, OneLetterNameOutsideTheFoldableRanges) {
    Fixture f("pages_lifecycle_one_letter_diary");
    f.saveEntry(BASE + 0, "FoxRunner гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "FoxRunner рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла FoxRunner, мы пили чай");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return R"([{"name": "Ā", "also": ["FoxRunner", "FoxRunner"]}])";
    };
    f.pass();

    const auto pages = f.state().pages;
    ASSERT_EQ(pages.size(), 1);
    EXPECT_TRUE(pages.contains("foxrunner")) << "the record must sit under the title's fold";
    EXPECT_FALSE(pages.contains("Ā")) << "not under the model-given name's fold";
    EXPECT_EQ(pages.at("foxrunner").title, "FoxRunner");
    EXPECT_FALSE(pages.at("foxrunner").ownedBodyFp.empty());
}

TEST(PageLifecycleUnit, HarnessPageIsRebuiltWhenDigestsChange) {
    MaintenanceJournalGuard guard("pages_lifecycle_refresh.jsonl");
    Fixture f("pages_lifecycle_refresh_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = namingByBody({ { "Лиса", "Лиса" } });
    f.pass();
    const auto before = f.pageFileText("Лиса");

    // the refresh runs without a model: the page is built by code, the extraction calls belong to the pass only
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        ADD_FAILURE() << "the refresh must not call the model";
        return "";
    };
    const auto requestsBeforeRefresh = f.requests;
    // the link index is warm before the refresh: the pages' notes are part of it
    f.diary.noteLinkCounts();

    // a digest naming Лиса appears (the pyramid wrote overnight): the refresh rebuilds the page over it
    f.saveDigest("digest-L4-0001 Верх", "# Верх\n- Лиса — соседка сверху\n\n## Sources\n- [[2000000000]]\n");
    const auto result = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });

    ASSERT_EQ(result.rebuilt, 1);
    ASSERT_EQ(result.rebuiltTitles.size(), 1);
    EXPECT_EQ(result.rebuiltTitles.first(), "Лиса");
    const auto page = f.diary.pages().list().front();
    EXPECT_EQ(page.title, "Лиса");   // the name is the file name: links pointing here keep resolving
    EXPECT_NE(page.note.find("- Лиса — соседка сверху ([[digest-L4-0001 Верх]])"), AString::NPOS);
    EXPECT_NE(page.note.find("## See also"), AString::NPOS);
    EXPECT_EQ(f.requests, requestsBeforeRefresh);   // the refresh added no model call

    // the next search sees the links the rebuilt page wrote: the write dropped the index the search ranks by
    const auto& links = f.diary.noteLinkCounts();
    const auto link = links.find(util::foldCase("digest-L4-0001 Верх"));
    ASSERT_NE(link, links.end());
    EXPECT_EQ(link->second, 1);   // the rebuilt page is the only note linking the digest so far

    auto rebuilt = findEvent(guard.file, "page.rebuilt");
    ASSERT_TRUE(rebuilt.hasValue());
    EXPECT_EQ((*rebuilt)["title"].asString(), "Лиса");
    EXPECT_GT((*rebuilt)["body_before"].asInt(), 0);
    EXPECT_EQ((*rebuilt)["body_after"].asInt(), static_cast<int>(Pages::bodySize(page.note)));

    // the ownership record moved with the body
    ASSERT_FALSE(f.state().pages.at("лиса").ownedBodyFp.empty());
    EXPECT_NE(f.state().pages.at("лиса").ownedDigestsFp, AString());

    // the same digests again: the trigger does not fire, the page stays as it is
    const auto second = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    EXPECT_EQ(second.rebuilt, 0);
    auto unchanged = findEvent(guard.file, "page.rebuild");
    ASSERT_TRUE(unchanged.hasValue());
    EXPECT_EQ((*unchanged)["reason"].asString(), "digest-set-unchanged");
    EXPECT_NE(f.pageFileText("Лиса"), before);   // the rebuilt body stays
}

TEST(PageLifecycleUnit, HandEditedPageIsNeverRefreshedWithoutForce) {
    MaintenanceJournalGuard guard("pages_lifecycle_hand_edit.jsonl");
    Fixture f("pages_lifecycle_hand_edit_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = namingByBody({ { "Лиса", "Лиса" } });
    f.pass();
    f.saveDigest("digest-L4-0001 Верх", "# Верх\n- Лиса — соседка сверху\n\n## Sources\n- [[2000000000]]\n");

    // a hand edits the body after the harness wrote it: the fingerprint no longer matches
    auto owned = f.diary.pages().list().front();
    owned.note = "Переписано вручную: только то, что я сама решила оставить.";
    f.diary.pages().save(owned);
    const auto handText = f.pageFileText("Лиса");

    const auto result = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });

    EXPECT_EQ(result.rebuilt, 0);
    EXPECT_EQ(f.pageFileText("Лиса"), handText);   // byte-identical: the hand edit stands
    auto skipped = findEvent(guard.file, "page.rebuild");
    ASSERT_TRUE(skipped.hasValue());
    EXPECT_EQ((*skipped)["reason"].asString(), "hand-edited");

    // a page the fixture wrote directly has no record at all: hand-made, the same fence
    f.diary.pages().save(Pages::Page { .title = "Белка", .note = "Воровала корм с балкона." });
    const auto handMade = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    EXPECT_EQ(handMade.rebuilt, 0);
    bool handMadeEvent = false;
    for (const auto& event : eventsOf(guard.file, "page.rebuild")) {
        handMadeEvent |= event["title"].asString() == "Белка" && event["reason"].asString() == "hand-made";
    }
    EXPECT_TRUE(handMadeEvent);
}

TEST(PageLifecycleUnit, ForceRebuildsHandMadeAndHandEditedPages) {
    Fixture f("pages_lifecycle_force_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = namingByBody({ { "Лиса", "Лиса" } });
    f.pass();
    f.saveDigest("digest-L4-0001 Верх", "# Верх\n- Лиса — соседка сверху\n\n## Sources\n- [[2000000000]]\n");
    f.saveDigest("digest-L4-0002 Белка", "# Белка\n- Белка воровала корм с балкона.");

    // hand-edited
    auto owned = f.diary.pages().list().front();
    owned.note = "Переписано вручную.";
    f.diary.pages().save(owned);
    // hand-made
    f.diary.pages().save(Pages::Page { .title = "Белка", .note = "Воровала корм с балкона." });

    // --title names pages; --force is the only way past a hand edit or a missing record
    const auto result = f.refresh(page_lifecycle::RefreshOptions {
      .apply = true, .titles = AStringVector { "Лиса", "Белка" }, .force = true });

    ASSERT_EQ(result.rebuilt, 2);
    EXPECT_TRUE(result.rebuiltTitles.contains("Лиса"));
    EXPECT_TRUE(result.rebuiltTitles.contains("Белка"));
    // pages sort by title: pin the Лиса file itself
    EXPECT_NE(f.pageFileText("Лиса").find("([[digest-L4-0001 Верх]])"), AString::NPOS);

    // the forced pages are harness-owned from now on: the next refresh respects the trigger again
    const auto second = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    EXPECT_EQ(second.rebuilt, 0);
}

TEST(PageLifecycleUnit, RefreshByAliasAndDryRunWritesNothing) {
    Fixture f("pages_lifecycle_dry_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session& messages) -> AString {
        return messages.last().content.contains("номер ноль") ? R"([{"name": "Лиса", "also": ["FoxRunner"]}])" : R"([{"name": "лиса"}])";
    };
    f.pass();
    f.saveDigest("digest-L4-0001 Верх", "# Верх\n- Лиса — соседка сверху\n\n## Sources\n- [[2000000000]]\n");

    // a dry run reports and journals, and writes nothing — neither the page nor the state
    const auto text = f.pageFileText("Лиса");
    const auto stateBefore = f.state().pages.at("лиса").ownedBodyFp;
    MaintenanceJournalGuard guard("pages_lifecycle_dry.jsonl");
    const auto dry = f.refresh(page_lifecycle::RefreshOptions { .titles = AStringVector { "FoxRunner" } });

    // the title under test is the alias: --title resolves through aliases the same way
    ASSERT_EQ(dry.wouldRebuild, 1);
    EXPECT_EQ(dry.rebuilt, 0);
    EXPECT_EQ(f.pageFileText("Лиса"), text);   // byte-identical
    EXPECT_EQ(f.state().pages.at("лиса").ownedBodyFp, stateBefore);
    auto would = findEvent(guard.file, "page.rebuild");
    ASSERT_TRUE(would.hasValue());
    EXPECT_EQ((*would)["reason"].asString(), "digest-set-changed");
    EXPECT_EQ((*would)["applied"].asBool(), false);
}

TEST(PageLifecycleUnit, RebuiltPageKeepsTitleAndFrontmatter) {
    // the pin: a rebuilt page keeps its file name and its frontmatter — only the body changes, so every link
    // pointing at the page keeps resolving, and a property she added by hand survives the refresh
    Fixture f("pages_lifecycle_frontmatter_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session& messages) -> AString {
        return messages.last().content.contains("номер ноль") ? R"([{"name": "Лиса", "also": ["FoxRunner"]}])" : R"([{"name": "лиса"}])";
    };
    f.pass();

    // she adds properties by hand (the note untouched: the body fingerprint still matches, the page is not
    // fenced off)
    auto owned = f.diary.pages().list().front();
    owned.properties << Pages::Property { .key = "mood", .value = "рыжее" };
    f.diary.pages().save(owned);

    f.saveDigest("digest-L4-0001 Верх", "# Верх\n- Лиса — соседка сверху\n\n## Sources\n- [[2000000000]]\n");
    const auto result = f.refresh(page_lifecycle::RefreshOptions { .apply = true, .all = true });
    ASSERT_EQ(result.rebuilt, 1);

    const auto page = f.diary.pages().list().front();
    EXPECT_EQ(page.title, "Лиса");
    ASSERT_EQ(page.aliases.size(), 1);
    EXPECT_EQ(page.aliases.first(), "FoxRunner");
    ASSERT_TRUE(page.property("mood").hasValue());
    EXPECT_EQ(*page.property("mood"), "рыжее");
    EXPECT_NE(page.note.find("([[digest-L4-0001 Верх]])"), AString::NPOS);
    // the file did not move and the frontmatter stands: [[Лиса]] resolves to the same note as before
    const auto fileAfter = f.pageFileText("Лиса");
    EXPECT_TRUE(fileAfter.startsWith("---"));
    EXPECT_NE(fileAfter.find("mood: рыжее"), AString::NPOS);
    EXPECT_NE(fileAfter.find("# Лиса"), AString::NPOS);   // the heading is the title, untouched
}

// ---------------------------------------------------------------- the state

TEST(PageLifecycleUnit, StateRoundTripsAndSurvivesAThrow) {
    Fixture f("pages_lifecycle_state_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Белка собирала орехи на балконе");
    f.onChat = namingByBody({ { "Лиса", "Лиса" }, { "Белка", "Белка" } });
    f.pass();

    const auto stateFile = f.diaryDir / ".kuni" / "pages_state.json";
    ASSERT_TRUE(stateFile.isRegularFileExists());
    const auto before = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(stateFile)));
    EXPECT_FALSE((f.diaryDir / ".kuni" / "pages_state.json.tmp").isRegularFileExists());   // atomic rename

    auto state = page_lifecycle::readState(f.diaryDir);
    EXPECT_EQ(state.scanned.size(), 3);
    ASSERT_EQ(state.names.size(), 2);   // Лиса has two entries, Белка one
    ASSERT_EQ(state.names.at("лиса").spellings.size(), 1);
    EXPECT_EQ(state.names.at("лиса").spellingCounts[0], 2);
    EXPECT_EQ(state.names.at("белка").entries.size(), 1);
    EXPECT_EQ(state.pages.size(), 0);

    page_lifecycle::saveState(f.diaryDir, state);
    const auto after = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(stateFile)));
    EXPECT_EQ(after, before);   // a state written back round-trips through the file byte for byte

    // a pass that throws must leave the file as it is: the third entry pushes the group over the threshold,
    // and the pages folder being a plain file makes Pages::save throw at the creation step
    f.saveEntry(BASE + 300, "Лиса пьёт чай");
    AFileOutputStream(f.diaryDir / "pages") << "not a directory";
    EXPECT_THROW(f.pass(), AException);
    const auto untouched = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(stateFile)));
    EXPECT_EQ(untouched, before);
    EXPECT_FALSE((f.diaryDir / ".kuni" / "pages_state.json.tmp").isRegularFileExists());
}

// ---------------------------------------------------------------- bootstrap

TEST(PageLifecycleUnit, BootstrapAdoptsWithoutModelCalls) {
    Fixture f("pages_lifecycle_bootstrap_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку");
    f.saveEntry(BASE + 100, "Белка собирала орехи на балконе");
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Соседка сверху." });
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        ADD_FAILURE() << "bootstrap must not call the model";
        return "";
    };

    const auto dry = page_lifecycle::bootstrap(f.diary, f.diaryDir, /* dryRun = */ true);
    EXPECT_EQ(dry.entriesScanned, 2);
    EXPECT_EQ(dry.pagesTracked, 1);
    EXPECT_FALSE((f.diaryDir / ".kuni" / "pages_state.json").isRegularFileExists());   // dry run writes nothing

    const auto result = page_lifecycle::bootstrap(f.diary, f.diaryDir);
    EXPECT_EQ(result.entriesScanned, 2);
    EXPECT_EQ(result.pagesTracked, 1);
    EXPECT_EQ(f.requests, 0);   // no model calls, and the first sleep will not re-scan the diary

    const auto state = f.state();
    EXPECT_EQ(state.scanned.size(), 2);
    ASSERT_EQ(state.pages.size(), 1);
    EXPECT_GT(state.pages.at("лиса").mtime, 0);   // the page starts with its current modification time
    EXPECT_EQ(state.pages.at("лиса").newEntries, 0);
    // no ownership record: a page the harness has not written counts as hand-made
    EXPECT_TRUE(state.pages.at("лиса").ownedBodyFp.empty());
    EXPECT_TRUE(state.names.empty());
    EXPECT_TRUE(state.pending.empty());
}

TEST(PageLifecycleUnit, DiscoverCreatesMissingPagesAndLeavesFilesAlone) {
    Fixture f("pages_lifecycle_discover_diary");
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Рукописная заметка." });
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    const auto before = f.pageFileText("Лиса");
    f.onChat = namingByBody({ { "Незнакомец", "Незнакомец" } });

    page_lifecycle::bootstrap(f.diary, f.diaryDir);
    auto options = page_lifecycle::PassOptions { .discover = true };
    const auto result = f.pass(options);

    ASSERT_EQ(result.pagesCreated, 1);
    EXPECT_EQ(result.createdTitles.first(), "Незнакомец");
    EXPECT_EQ(f.pageFileText("Лиса"), before);   // the existing page file was never overwritten
    const auto state = f.state();
    EXPECT_EQ(state.scanned.size(), 3);   // every entry became scanned
    EXPECT_TRUE(state.names.empty());
}

TEST(PageLifecycleUnit, EvidenceRefreshUsesExactCitationsAndRetriesInvalidSelections) {
    MaintenanceJournalGuard guard("pages_lifecycle_evidence.jsonl");
    Fixture f("pages_lifecycle_evidence_diary");
    constexpr AStringView FACT = "Лиса открыла мастерскую и провела первый урок акварели.";
    f.saveEntry(BASE, FACT);
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Короткий обзор." });
    constexpr AStringView HAND_MADE = "Белка открыла мастерскую и провела первый урок акварели.";
    f.saveEntry(BASE + 100, HAND_MADE);
    f.diary.pages().save(Pages::Page { .title = "Белка", .note = "Её собственный текст." });
    const auto original = f.pageFileText("Лиса");
    const auto originalHandMade = f.pageFileText("Белка");

    page_lifecycle::State state;
    state.pages["лиса"] = {
        .title = "Лиса",
        .ownedBodyFp = page_lifecycle::bodyFingerprint("Короткий обзор."),
    };
    page_lifecycle::saveState(f.diaryDir, state);

    const auto dry = f.refresh({ .all = true, .openAI = f.openAI });
    EXPECT_EQ(dry.wouldRebuild, 1);
    EXPECT_EQ(dry.evidenceRequests, 0);
    EXPECT_EQ(f.pageFileText("Лиса"), original);

    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        EXPECT_EQ(params.config.model, config().llmDiary.model);
        EXPECT_TRUE(params.responseFormat.hasValue());
        EXPECT_TRUE(messages.last().content.contains(FACT));
        EXPECT_FALSE(messages.last().content.contains(HAND_MADE));
        return R"({"picks":[2]})";
    };
    const auto rejected = f.refresh({ .apply = true, .all = true, .openAI = f.openAI });
    EXPECT_EQ(rejected.evidenceRequests, 1);
    EXPECT_EQ(rejected.evidenceFailures, 1);
    EXPECT_EQ(rejected.rebuilt, 0);
    EXPECT_EQ(f.pageFileText("Лиса"), original);
    EXPECT_TRUE(f.state().pages.at("лиса").ownedEvidenceFp.empty());

    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString { return R"({"picks":[1]})"; };
    const auto saved = f.refresh({ .apply = true, .all = true, .openAI = f.openAI });
    ASSERT_EQ(saved.rebuilt, 1);
    EXPECT_EQ(saved.evidenceRequests, 1);
    EXPECT_EQ(saved.evidenceFailures, 0);
    const auto rewritten = f.pageFileText("Лиса");
    EXPECT_TRUE(rewritten.contains("## Details"));
    const auto entries = f.diary.list();
    const auto source = std::ranges::find(entries, AString(FACT), &Diary::EntryEx::freeformBody);
    ASSERT_NE(source, entries.end());
    EXPECT_TRUE(rewritten.contains("{} ([[{}]])"_format(FACT, source->fileStemOrId())));
    EXPECT_EQ(f.pageFileText("Белка"), originalHandMade);
    EXPECT_FALSE(f.state().pages.at("лиса").ownedEvidenceFp.empty());

    const auto unchanged = f.refresh({ .apply = true, .all = true, .openAI = f.openAI });
    EXPECT_EQ(unchanged.rebuilt, 0);
    EXPECT_EQ(unchanged.evidenceRequests, 0);
    EXPECT_EQ(f.pageFileText("Лиса"), rewritten);
}

TEST(PageLifecycleUnit, EvidenceRefreshPreservesConcurrentManualEdit) {
    Fixture f("pages_lifecycle_evidence_stale_diary");
    f.saveEntry(BASE, "Лиса открыла мастерскую и провела первый урок акварели.");
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Первый текст." });

    page_lifecycle::State state;
    state.pages["лиса"] = {
        .title = "Лиса",
        .ownedBodyFp = page_lifecycle::bodyFingerprint("Первый текст."),
    };
    page_lifecycle::saveState(f.diaryDir, state);

    f.onChat = [&](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        auto updated = f.diary.pages().list().first();
        updated.note = "Правка из Obsidian.";
        f.diary.pages().save(updated);
        return R"({"picks":[1]})";
    };

    const auto stale = f.refresh({ .apply = true, .all = true, .openAI = f.openAI });
    EXPECT_EQ(stale.evidenceRequests, 1);
    EXPECT_EQ(stale.rebuilt, 0);
    EXPECT_TRUE(f.pageFileText("Лиса").contains("Правка из Obsidian."));
    EXPECT_FALSE(f.state().pages.at("лиса").pendingWrite.hasValue());
    EXPECT_EQ(f.refresh({ .apply = true, .all = true, .openAI = f.openAI }).evidenceRequests, 0);
}

TEST(PageLifecycleUnit, ModelSeesGroundedDetailsBeforeTheOverview) {
    Fixture f("pages_lifecycle_evidence_first_diary");
    const Pages::Page page {
        .title = "Лиса",
        .note = "Лиса ведёт несколько кружков.\n\n"
                "## Details\n- Лиса провела открытый урок. ([[lesson]])\n\n"
                "## See also\n- [[lesson]]\n",
    };
    const auto rendered = f.diary.pages().noteForModel(page);
    EXPECT_TRUE(rendered.startsWith("## Details\n- Лиса провела открытый урок. ([[lesson]])"));
    EXPECT_TRUE(rendered.contains("Лиса ведёт несколько кружков."));
    EXPECT_TRUE(rendered.endsWith("## See also\n- [[lesson]]\n"));
}
