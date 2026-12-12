//
// Tests for the page lifecycle (PageLifecycle): the nightly entity pass — three entries naming a person give a
// page drafted in the character's voice, one or two give a candidate; the conservative folding never merges two
// names; the harness never overwrites a page file; a poison entry is retried and given up without holding the
// pass hostage; five failed requests stop it; grown pages and candidates are listed once in their windows; the
// dump carries the list in its tail and journals what she made of it; the state round-trips and survives a pass
// that throws; the bootstrap adopts the diary without a model call. Offline: OpenAIMock, fictional cast only.
//

#include <PageLifecycle.h>
#include <config.h>
#include <prompts.h>

#include "OpenAIMock.h"
#include "common.h"
#include "util/await_synchronously.h"
#include "util/diary_save_entries.h"

#include <AUI/IO/AFileInputStream.h>
#include <AUI/IO/AFileOutputStream.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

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
    response.choices = { IOpenAIChat::Response::Choice { .index = 0,
                                                         .message = std::move(message),
                                                         .finish_reason = "stop" } };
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
bool isDraftPrompt(const IOpenAIChat::Params& params) { return params.systemPrompt.contains("ведёшь рабочие заметки"); }

/**
 * @brief The subject's own title, as the about-check is expected to answer it: the check's user prompt opens
 *       with "Заголовок страницы: <title>".
 */
AString aboutTheSubjectAnswer(AStringView aboutPrompt) {
    const auto line = AStringView(aboutPrompt).split('\n').first();
    const auto colon = line.find(": ");
    EXPECT_NE(colon, AStringView::NPOS);
    return R"({"about": ")" + AString(line.substr(colon + 2)) + R"("})";
}

/**
 * @brief One lifecycle fixture: a scratch diary, a chat mock dispatching on the prompt kind, an embedding mock
 *       and the pinned clock. `onChat` answers per request; an unset one fails the request the way a gone
 *       endpoint does.
 */
struct Fixture {
    APath diaryDir;
    _<OpenAIMock> openAI = _new<OpenAIMock>();
    Diary diary;
    std::function<AString(const IOpenAIChat::Params&, const IOpenAIChat::Session&)> onChat;

    /**
     * @brief The answer of the about-subject check; empty means the common case - the check is answered with
     *       the subject's own title (the draft is about its subject).
     */
    AString aboutCheckAnswer;
    int requests = 0;
    AVector<IOpenAIChat::Session> chatContexts;

    explicit Fixture(AStringView name)
        : diaryDir(makeLifecycleDiaryDir(name)), diary(Diary::Init { .diaryDir = diaryDir, .openAI = openAI }) {
        ON_CALL(*openAI, chatStreaming).WillByDefault([&](IOpenAIChat::Params params, IOpenAIChat::Session messages)
                                                          -> _<IOpenAIChat::StreamingResponse> {
            ++requests;
            chatContexts.push_back(messages);
            // the about check is recognized by a body phrase: the new seed asks "is this page about the subject",
            // an older runtime file (the seeds are data) asked the whom-question - both are answered here
            if (params.systemPrompt.contains("о субъекте заголовка") ||
                params.systemPrompt.contains("о ком эта страница")) {
                return makeStreamingResponse(aboutCheckAnswer.empty()
                                               ? aboutTheSubjectAnswer(messages.last().content)
                                               : aboutCheckAnswer);
            }
            if (!onChat) {
                throw AException("no handler: unexpected chat request");
            }
            return makeStreamingResponse(onChat(params, messages));
        });
        ON_CALL(*openAI, embedding).WillByDefault(
          [](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3)); });
    }

    void saveEntry(std::int64_t id, AString body) {
        diary.save(Diary::EntryEx { .id = "{}"_format(id), .freeformBody = std::move(body) });
        // Diary::save only writes the file: the cached listing must be invalidated, or the next pass
        // would not see the entries saved between the passes (in production the dump path reloads)
        diary.reload();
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

    page_lifecycle::PassResult pass() {
        return pass(page_lifecycle::PassOptions {});
    }

    page_lifecycle::State state() const { return page_lifecycle::readState(diaryDir); }

    [[nodiscard]]
    AString pageFileText(AStringView title) const {
        return AString::fromUtf8(AByteBuffer::fromStream(
          AFileInputStream(diaryDir / "pages" / "{}.md"_format(Diary::sanitizeFileName(AString(title))))));
    }
};

/**
 * @brief A page draft the harness accepts: the note is within the bounds and carries no header lines.
 */
AString draftAnswer(AStringView title, AStringView aliasesLine, AStringView note) {
    return AString() + "Page: " + AString(title) + "\n" +
           (aliasesLine.empty() ? AString {} : "Aliases: " + AString(aliasesLine) + "\n") + AString(note);
}

const char* GOOD_LISA_NOTE =
  "Я гуляю с ней по вечерам, она рисует акварелью и любит кошек. Мы договорились сходить в ботанический сад в "
  "следующем месяце, я жду этого. Она моя соседка сверху, и у неё рыжий хвост.";   // fictional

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

TEST(PageLifecycleUnit, ThreeEntriesCreatePageWithOwnAliases) {
    MaintenanceJournalGuard guard("pages_lifecycle_create.jsonl");
    Fixture f("pages_lifecycle_create_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса again: у неё рыжий хвост и лукавые глаза");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    // the first entry carries the other spelling: the group's alias material comes from the entries, not from
    // the model's own Aliases: line
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Лиса Хитрюга", "FoxRunner, Лисичка", GOOD_LISA_NOTE);
        }
        EXPECT_TRUE(isExtractionPrompt(params)) << messages.last().content;
        return messages.last().content.contains("номер ноль") ? R"([{"name": "Лиса", "also": ["FoxRunner"]}])"
                                                              : R"([{"name": "лиса"}])";
    };

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    ASSERT_EQ(result.createdTitles.size(), 1);
    EXPECT_EQ(result.createdTitles.first(), "Лиса");
    EXPECT_EQ(result.requests, 5);   // three extractions + one draft + one about-subject check

    auto pages = f.diary.pages().list();
    ASSERT_EQ(pages.size(), 1);
    const auto& page = pages.front();
    EXPECT_EQ(page.title, "Лиса");   // the pass's name, not the model's "Лиса Хитрюга"
    EXPECT_EQ(page.aliases.size(), 1);   // the model's Aliases: line was replaced by the pass's own list
    EXPECT_EQ(page.aliases.first(), "FoxRunner");
    EXPECT_FALSE(page.id().hasValue());   // an entity page carries no key
    EXPECT_TRUE(page.note.contains("Я гуляю"));

    auto written = findEvent(guard.file, "page.written");
    ASSERT_TRUE(written.hasValue());
    EXPECT_EQ((*written)["title"].asString(), "Лиса");
    EXPECT_EQ((*written)["created"].asBool(), true);

    auto passEvent = findEvent(guard.file, "pages.pass");
    ASSERT_TRUE(passEvent.hasValue());
    EXPECT_EQ((*passEvent)["created_titles"][0].asString(), "Лиса");
    EXPECT_EQ((*passEvent)["entries_scanned"].asInt(), 3);

    // the name became a page: no unmatched group, no pending list
    const auto state = f.state();
    EXPECT_TRUE(state.names.empty());
    EXPECT_TRUE(state.pending.empty());
    EXPECT_EQ(state.scanned.size(), 3);
}

TEST(PageLifecycleUnit, DraftAliasesAreValidatedAway) {
    Fixture f("pages_lifecycle_aliases_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку номер ноль");
    f.saveEntry(BASE + 100, "Лиса рисует акварелью");
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        if (isDraftPrompt(params)) {
            // the model claims a spelling that belongs to nobody and an over-short one: both must go
            return draftAnswer("Лиса Хитрюга", "Лисичка, ая, @FoxRunner, FoxRunner", GOOD_LISA_NOTE);
        }
        EXPECT_TRUE(isExtractionPrompt(params));
        return messages.last().content.contains("номер ноль") ? R"([{"name": "Лиса", "also": ["FoxRunner"]}])"
                                                              : R"([{"name": "лиса"}])";
    };

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    const auto page = f.diary.pages().list().front();
    // the title is the name the pass decided on (the most frequent spelling), not what the model wrote
    EXPECT_EQ(page.title, "Лиса");
    // only the group's own spelling of the same folded name survives: Лисичка was never met in the entries,
    // "ая" is too short, @FoxRunner folds onto FoxRunner which is a real spelling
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
    EXPECT_EQ(result.requests, 3);   // no draft calls
    ASSERT_EQ(result.candidatesTitles.size(), 2);
    EXPECT_EQ(result.candidatesTitles[0], "Белка");       // two entries first
    EXPECT_EQ(result.candidatesTitles[1], "Незнакомец");  // then the single one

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

TEST(PageLifecycleUnit, FunctionWordsNeverBecomeNames) {
    Fixture f("pages_lifecycle_function_words_diary");
    f.saveEntry(BASE + 0, "мне написали странное сообщение вечером");
    f.saveEntry(BASE + 100, "мне снова пришло то же самое");
    f.saveEntry(BASE + 200, "мне это надоело окончательно");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return R"([{"name": "мне"}])";
    };

    const auto result = f.pass();

    // a pronoun names nothing: no group, no draft (three extractions, not a single page call), no page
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
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Лиса", "", GOOD_LISA_NOTE);
        }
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
    f.onChat = namingByBody({ { "пришёл на встречу", "Пётр Смирнов" },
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
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("лиса", "", GOOD_LISA_NOTE);
        }
        return namingByBody({ { "Лиса", "Лиса" }, { "лиса", "лиса" }, { "ЛИСА", "ЛИСА" } })(params, messages);
    };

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
    f.diary.pages().save(Pages::Page { .title = "Лиса", .aliases = AStringVector { "Пётр Смирнов" },
                                       .note = "Соседка сверху, любит кошек." });
    f.saveEntry(BASE + 0, "Пётр Смирнов опять сверлил стену утром");
    f.saveEntry(BASE + 100, "Пётр Смирнов извинился вечером");
    f.saveEntry(BASE + 200, "Пётр Смирнов пообещал тишину");

    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    EXPECT_EQ(result.requests, 3);   // extractions only: the name resolves, no draft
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
    // threshold — but the name now resolves to the page, so the pass must not draft over her file
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Рукописная заметка, переписанная ею." });
    f.saveEntry(BASE + 200, "Вечером снова гуляла Лиса, мы пили чай");
    const auto before = f.pageFileText("Лиса");
    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    EXPECT_EQ(f.pageFileText("Лиса"), before);   // byte-identical
    const auto state = f.state();
    EXPECT_TRUE(state.names.empty());   // the group dissolved into the page
}

TEST(PageLifecycleUnit, CollidingDraftTitleIsRejected) {
    Fixture f("pages_lifecycle_collision_diary");
    f.diary.pages().save(Pages::Page { .title = "Лиса", .note = "Соседка сверху." });
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            // the model confuses the entity with an existing page: rejected whole, both attempts
            return draftAnswer("Лиса", "", "Я не знаю, кто это, но он писал мне трижды. Пустышка. Пока не пишу "
                                           "ничего больше об этом человеке, подожду следующих записей.");
        }
        return R"([{"name": "Незнакомец"}])";
    };

    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    EXPECT_EQ(result.requests, 5);   // three extractions + two draft attempts
    const auto state = f.state();
    // the group stays with a failure count and is retried on a later pass
    ASSERT_EQ(state.names.size(), 1);
    EXPECT_EQ(state.names.at("незнакомец").draftFailures, 1);
}

// ---------------------------------------------------------------- the about-subject checks

TEST(PageLifecycleUnit, MechanicalCheckRejectsAForeignSubject) {
    const AVector<Pages::Page> others = {
      Pages::Page { .title = "Белка", .aliases = AStringVector { "Белочка" }, .note = "Воровала корм с балкона." },
    };

    // four occurrences of another page's name: rejected even though the subject is around
    auto reason = page_lifecycle::aboutRejectReason(
      "Я гуляла с Белкой в парке. Белка собирала орехи. Потом Белка убежала, и Белка вернулась.", { "Лиса" },
      others);
    ASSERT_TRUE(reason.hasValue());

    // a single foreign mention outweighs the subject that is never named (the draft says «он» elsewhere)
    reason = page_lifecycle::aboutRejectReason("Он написал мне первым, а Белка подтвердила.", { "Незнакомец" },
                                               others);
    ASSERT_TRUE(reason.hasValue());

    // the check folds the way the app folds names: case means nothing
    reason = page_lifecycle::aboutRejectReason("белочка пришла утром", { "Лиса" }, others);
    ASSERT_TRUE(reason.hasValue());
}

TEST(PageLifecycleUnit, MechanicalCheckPassesAPronounDraft) {
    const AVector<Pages::Page> others = {
      Pages::Page { .title = "Белка", .note = "Воровала корм с балкона." },
      Pages::Page { .title = "Лиса Хитрюга", .aliases = AStringVector { "FoxRunner", "Лисичка" }, .note = "ч" },
    };

    // «он» throughout: no name stands, nothing outweighs anything
    EXPECT_FALSE(page_lifecycle::aboutRejectReason(
      "Он написал мне первым и спросил про встречу. Он умеет исчезать. Я жду его ответа, он обещал вернуться.",
      { "Незнакомец" }, others).hasValue());

    // the subject's own name outweighs a single foreign mention (1 <= 2 and 1 <= 3)
    EXPECT_FALSE(
      page_lifecycle::aboutRejectReason("Лиса пришла утром. Лиса рисует. Белка смотрела. Лиса ушла.", { "Лиса" },
                                        others).hasValue());
}

TEST(PageLifecycleUnit, MechanicalCheckIgnoresShortNames) {
    const AVector<Pages::Page> others = {
      Pages::Page { .title = "Як", .note = "Живёт на крыше." },   // two codepoints: too short to mean anybody
    };
    EXPECT_FALSE(page_lifecycle::aboutRejectReason("Як Як Як Як пришёл", { "Лиса" }, others).hasValue());
}

TEST(PageLifecycleUnit, AboutCheckAnswerParsing) {
    const AStringVector subject = { "Незнакомец", "Мефодий" };
    const AVector<Pages::Page> others = { Pages::Page { .title = "Белка", .note = "сестра" } };

    // the boolean verdict the new seed asks for
    EXPECT_TRUE(page_lifecycle::aboutCheckVerdict(R"({"about": true})", "Незнакомец", subject, others).accepted);
    EXPECT_TRUE(page_lifecycle::aboutCheckVerdict("```json\n{\"about\": true}\n```", "Незнакомец", subject,
                                                  others).accepted);
    EXPECT_FALSE(page_lifecycle::aboutCheckVerdict(R"({"about": false})", "Незнакомец", subject, others).accepted);
    EXPECT_FALSE(
      page_lifecycle::aboutCheckVerdict(R"({"about": false})", "Незнакомец", subject, others).unparsable);

    // the judge answering with a name instead: the subject or an alias accepts
    auto verdict = page_lifecycle::aboutCheckVerdict(R"({"about": "Незнакомец"})", "Незнакомец", subject, others);
    EXPECT_TRUE(verdict.accepted);
    EXPECT_EQ(*verdict.name, "Незнакомец");
    EXPECT_TRUE(page_lifecycle::aboutCheckVerdict("```json\n{\"about\": \"незнакомец\"}\n```", "Незнакомец",
                                                  subject, others).accepted);
    EXPECT_TRUE(
      page_lifecycle::aboutCheckVerdict(R"({"about": "Мефодий"})", "Незнакомец", subject, others).accepted);

    // a role or a real name the judge answers instead of the boolean: the judge describing the subject, accepts
    verdict = page_lifecycle::aboutCheckVerdict(R"({"about": "подруга"})", "Незнакомец", subject, others);
    EXPECT_TRUE(verdict.accepted);
    EXPECT_EQ(*verdict.name, "подруга");

    // naming a different existing page rejects, and it is a someone-else rejection, not an unparsable one
    verdict = page_lifecycle::aboutCheckVerdict(R"({"about": "Белка"})", "Незнакомец", subject, others);
    EXPECT_FALSE(verdict.accepted);
    EXPECT_FALSE(verdict.unparsable);
    EXPECT_EQ(*verdict.name, "Белка");

    // unparsable answers reject as unparsable
    verdict = page_lifecycle::aboutCheckVerdict("это не json вообще ни разу", "Незнакомец", subject, others);
    EXPECT_FALSE(verdict.accepted);
    EXPECT_TRUE(verdict.unparsable);
    verdict = page_lifecycle::aboutCheckVerdict(R"({"noabout": "Незнакомец"})", "Незнакомец", subject, others);
    EXPECT_FALSE(verdict.accepted);
    EXPECT_TRUE(verdict.unparsable);
    verdict = page_lifecycle::aboutCheckVerdict(R"({"about": ""})", "Незнакомец", subject, others);
    EXPECT_FALSE(verdict.accepted);
    EXPECT_TRUE(verdict.unparsable);
}

TEST(PageLifecycleUnit, ModelCheckRejectsOnSomeoneElse) {
    MaintenanceJournalGuard guard("pages_lifecycle_rejected.jsonl");
    Fixture f("pages_lifecycle_rejected_diary");
    f.diary.pages().save(Pages::Page { .title = "Белка", .note = "Воровала корм с балкона." });
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            // no foreign name in the note: the mechanical check passes, the model check decides
            return draftAnswer("Незнакомец", "",
                               "Он написал мне первым и спросил про встречу, потом пропал на неделю. Я пока "
                               "не поняла, кто это, но он явно из одного моего чата. Подожду, пока он снова "
                               "объявится, и запишу, что он умеет исчезать.");
        }
        EXPECT_TRUE(isExtractionPrompt(params));
        return R"([{"name": "Незнакомец"}])";
    };
    f.aboutCheckAnswer = R"({"about": "Белка"})";

    const auto result = f.pass();

    // a rejected draft is not a page: the only page around is the Белка one the fixture wrote
    EXPECT_EQ(result.pagesCreated, 0);
    const auto pages = f.diary.pages().list();
    ASSERT_EQ(pages.size(), 1);
    EXPECT_EQ(pages.first().title, "Белка");

    auto rejected = findEvent(guard.file, "page.draft_rejected");
    ASSERT_TRUE(rejected.hasValue());
    EXPECT_EQ((*rejected)["title"].asString(), "Незнакомец");
    EXPECT_EQ((*rejected)["reason"].asString(), "model-someone-else");
    EXPECT_EQ((*rejected)["about"].asString(), "Белка");
    EXPECT_EQ((*rejected)["what"].asString(), "the model check said: «Белка»");

    const auto state = f.state();
    ASSERT_EQ(state.names.size(), 1);
    EXPECT_EQ(state.names.at("незнакомец").draftFailures, page_lifecycle::DRAFT_GIVE_UP_AFTER);
    // she writes the page herself: the name went to the candidates list, with its entries
    ASSERT_EQ(state.pending.candidates.size(), 1);
    EXPECT_EQ(state.pending.candidates.first().name, "Незнакомец");
    EXPECT_EQ(state.pending.candidates.first().entries.size(), 3);
}

TEST(PageLifecycleUnit, ModelCheckRejectsUnparsableAnswer) {
    MaintenanceJournalGuard guard("pages_lifecycle_unparsable.jsonl");
    Fixture f("pages_lifecycle_unparsable_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Незнакомец", "",
                               "Он написал мне первым и спросил про встречу, потом пропал на неделю. Я пока "
                               "не поняла, кто это, но он явно из одного моего чата. Подожду, пока он снова "
                               "объявится, и запишу, что он умеет исчезать.");
        }
        return R"([{"name": "Незнакомец"}])";
    };
    f.aboutCheckAnswer = "это не json вообще ни разу";

    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    auto rejected = findEvent(guard.file, "page.draft_rejected");
    ASSERT_TRUE(rejected.hasValue());
    EXPECT_EQ((*rejected)["reason"].asString(), "model-unparsable");
    EXPECT_FALSE(rejected->contains("about"));   // nothing to quote: the answer did not parse
    ASSERT_EQ(f.state().pending.candidates.size(), 1);
}

TEST(PageLifecycleUnit, ModelCheckPassesOnSubject) {
    Fixture f("pages_lifecycle_about_ok_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Незнакомец", "",
                               "Он написал мне первым и спросил про встречу, потом пропал на неделю. Я пока "
                               "не поняла, кто это, но он явно из одного моего чата. Подожду, пока он снова "
                               "объявится, и запишу, что он умеет исчезать.");
        }
        return R"([{"name": "Незнакомец"}])";
    };
    f.aboutCheckAnswer = R"({"about": true})";

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    EXPECT_EQ(result.createdTitles.first(), "Незнакомец");
    EXPECT_TRUE(f.state().names.empty());
}

TEST(PageLifecycleUnit, PronounDraftPassesTheAboutCheck) {
    // the defect this check must not reproduce: a first-person draft that never names its subject - only
    // «она» and «подруга» stand in the note. The mechanical check passes it (no page names stand at all),
    // the judge answers true, and the page is written.
    Fixture f("pages_lifecycle_pronoun_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Незнакомец", "",
                               "Он написал мне первым и спросил про встречу, потом пропал на неделю. Она моя "
                               "подруга из одного чата, хотя имя её я пока не записала. Подожду, пока он снова "
                               "объявится, и спрошу про встречу ещё раз.");
        }
        return R"([{"name": "Незнакомец"}])";
    };
    f.aboutCheckAnswer = R"({"about": true})";

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    EXPECT_EQ(result.createdTitles.first(), "Незнакомец");
    EXPECT_TRUE(f.state().names.empty());
}

TEST(PageLifecycleUnit, RoleAnswerPassesTheAboutCheck) {
    // the judge answering with a role instead of the boolean - «подруга» - is the judge describing whom the
    // page is about: it accepts, it is not a someone-else rejection
    MaintenanceJournalGuard guard("pages_lifecycle_role.jsonl");
    Fixture f("pages_lifecycle_role_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Незнакомец", "",
                               "Он написал мне первым и спросил про встречу, потом пропал на неделю. Она моя "
                               "подруга из одного чата, хотя имя её я пока не записала. Подожду, пока он снова "
                               "объявится, и спрошу про встречу ещё раз.");
        }
        return R"([{"name": "Незнакомец"}])";
    };
    f.aboutCheckAnswer = R"({"about": "подруга"})";

    const auto result = f.pass();

    ASSERT_EQ(result.pagesCreated, 1);
    EXPECT_EQ(result.createdTitles.first(), "Незнакомец");
    EXPECT_FALSE(findEvent(guard.file, "page.draft_rejected").hasValue());
}

TEST(PageLifecycleUnit, FalseVerdictRejectsAPersonWithoutAPage) {
    // a draft about somebody who has no page, and the judge says so: rejected with model-someone-else,
    // the name goes to her candidates list
    MaintenanceJournalGuard guard("pages_lifecycle_false_verdict.jsonl");
    Fixture f("pages_lifecycle_false_verdict_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Незнакомец", "",
                               "Он написал мне первым и спросил про встречу, потом пропал на неделю. Я пока "
                               "не поняла, кто это, но он явно из одного моего чата. Подожду, пока он снова "
                               "объявится, и запишу, что он умеет исчезать.");
        }
        return R"([{"name": "Незнакомец"}])";
    };
    f.aboutCheckAnswer = R"({"about": false})";

    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    EXPECT_TRUE(f.diary.pages().list().empty());
    auto rejected = findEvent(guard.file, "page.draft_rejected");
    ASSERT_TRUE(rejected.hasValue());
    EXPECT_EQ((*rejected)["reason"].asString(), "model-someone-else");
    EXPECT_FALSE(rejected->contains("about"));   // the verdict was a plain false: nothing to quote
    EXPECT_EQ((*rejected)["what"].asString(),
              "the model check said the page is not mainly about the subject");
    ASSERT_EQ(f.state().pending.candidates.size(), 1);
    EXPECT_EQ(f.state().pending.candidates.first().name, "Незнакомец");
}

TEST(PageLifecycleUnit, MechanicalRejectionSkipsTheModelCheck) {
    Fixture f("pages_lifecycle_mechanical_diary");
    f.diary.pages().save(Pages::Page { .title = "Белка", .note = "Воровала корм с балкона." });
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.saveEntry(BASE + 100, "Незнакомец спросил про встречу");
    f.saveEntry(BASE + 200, "Незнакомец пропал на неделю");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            // the note is about Белка, five occurrences: the mechanical check rejects it outright
            return draftAnswer("Незнакомец", "",
                               "Белка написала мне первой. Белка спросила про встречу. Белка пропала на "
                               "неделю, потом Белка вернулась, и Белка снова пропала.");
        }
        return R"([{"name": "Незнакомец"}])";
    };
    f.aboutCheckAnswer = R"({"about": "Белка"})";   // what the model would have said: it must not even be asked

    const auto result = f.pass();

    EXPECT_EQ(result.pagesCreated, 0);
    EXPECT_EQ(result.requests, 4);   // three extractions + one draft: no about-check request was made
    const auto state = f.state();
    ASSERT_EQ(state.names.size(), 1);
    EXPECT_EQ(state.names.at("незнакомец").draftFailures, page_lifecycle::DRAFT_GIVE_UP_AFTER);
    ASSERT_EQ(state.pending.candidates.size(), 1);
}

// ---------------------------------------------------------------- poison entries, failed requests

TEST(PageLifecycleUnit, PoisonEntryIsRetriedAndGivenUp) {
    Fixture f("pages_lifecycle_poison_diary");
    f.saveEntry(BASE + 0, "Лиса гуляла по парку");
    f.saveEntry(BASE + 100, "Незнакомец написал мне первым, странный разговор");
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        if (isExtractionPrompt(params)) {
            if (messages.last().content.contains("Незнакомец")) {
                return "это не json вообще ни разу";
            }
            return R"([{"name": "Лиса"}])";
        }
        return draftAnswer("Лиса", "", "Я гуляю с ней по вечерам, она рисует акварелью и любит кошек. Мы "
                                       "договорились сходить в ботанический сад, я жду этого. Соседка сверху.");
    };

    const auto first = f.pass();
    EXPECT_EQ(first.requests, 3);   // the good entry + the poison entry's attempt and retry
    ASSERT_EQ(f.state().entryFailures.size(), 1);   // one poison entry with one failed pass
    EXPECT_EQ(f.state().entryFailures.begin()->second, 1);

    // NOW is pinned: the same entry fails again on every pass, until the third one gives it up
    const auto second = f.pass();
    EXPECT_EQ(second.requests, 2);
    const auto third = f.pass();
    EXPECT_EQ(third.requests, 2);
    EXPECT_EQ(f.state().entryFailures.size(), 0);   // given up after three failed passes
    EXPECT_EQ(f.state().scanned.size(), 2);

    const auto fourth = f.pass();
    EXPECT_EQ(fourth.requests, 0);   // the pass ends, nothing left to ask
}

TEST(PageLifecycleUnit, PoisonEntryReachesThreePassesBeforeGiveUp) {
    Fixture f("pages_lifecycle_poison_count_diary");
    f.saveEntry(BASE + 0, "Незнакомец написал мне первым, странный разговор");
    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return "не json";
    };

    EXPECT_EQ(f.pass().requests, 2);
    ASSERT_EQ(f.state().entryFailures.size(), 1);
    EXPECT_EQ(f.state().entryFailures.begin()->second, 1);
    EXPECT_EQ(f.state().scanned.size(), 0);   // retried on a later pass

    EXPECT_EQ(f.pass().requests, 2);
    EXPECT_EQ(f.state().entryFailures.begin()->second, 2);

    EXPECT_EQ(f.pass().requests, 2);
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
    // one stream at a time: two attempts per entry; a transport failure is not retried in-flight, the third
    // entry dies on its first attempt at the fifth failure in a row
    EXPECT_EQ(result.requests, 5);
    EXPECT_EQ(f.state().scanned.size(), 0);   // nothing was extracted; the rest waits for the next pass
    auto error = findEvent(guard.file, "maintenance.error");
    ASSERT_TRUE(error.hasValue());
    EXPECT_EQ((*error)["stage"].asString(), "pages.pass");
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

// ---------------------------------------------------------------- the list and its windows

TEST(PageLifecycleUnit, ListHoldsFivePerKindAndRespectsCooldowns) {
    Fixture f("pages_lifecycle_list_diary");
    const AStringVector names = { "Незнакомец", "Белка", "Волк", "Ёж", "Крот", "Сова" };
    int id = 0;
    for (const auto& name : names) {
        f.saveEntry(BASE + (id++) * 100, "{} встретился мне утром первый раз"_format(name));
        f.saveEntry(BASE + (id++) * 100, "{} встретился мне вечером второй раз"_format(name));
    }
    f.onChat = namingByBody({ { "Незнакомец", "Незнакомец" },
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
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session& messages) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Лиса", "",
                               "Я гуляю с ней по вечерам, она рисует акварелью и любит кошек. Мы договорились "
                               "сходить в ботанический сад в следующем месяце, я жду этого. Она соседка сверху.");
        }
        return messages.last().content.contains("Незнакомец") ? R"([{"name": "Незнакомец"}])"
                                                              : R"([{"name": "Лиса"}])";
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
               "кто это, буду ждать следующих сообщений от него, потом решу, кто он такой вообще.";
    };
    IOpenAIChat::Session context;
    context << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                                      .content = "<message chat_id=\"1\">привет</message>" };
    const auto entries =
      util::await_synchronously(util::diarySaveEntries(f.diary, context, { .systemPrompt = "тест" }, ASet<std::int64_t> {}, tail));
    EXPECT_EQ(entries.size(), 0);   // the piece was a page, not an entry
    bool wroteStranger = false;
    for (const auto& page : f.diary.pages().list()) {
        wroteStranger |= page.title == "Незнакомец";
    }
    ASSERT_EQ(f.diary.pages().list().size(), 2);
    EXPECT_TRUE(wroteStranger);

    const auto acted = eventsOf(guard.file, "pages.list_acted");
    ASSERT_EQ(acted.size(), 1);
    EXPECT_EQ(acted[0]["written_titles"][0].asString(), "Незнакомец");
    EXPECT_EQ(acted[0]["not_written_titles"].asArray().size(), 0);   // nothing she ignored
}

TEST(PageLifecycleUnit, WithoutAListThePromptIsUnchanged) {
    Fixture f("pages_lifecycle_prompt_diary");
    const auto before = prompts().diarySave;

    f.onChat = [](const IOpenAIChat::Params&, const IOpenAIChat::Session&) -> AString {
        return "Обычный ответ, длиннее двадцати символов, чтобы сохраниться как запись.";
    };
    IOpenAIChat::Session context;
    context << IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                                      .content = "<message chat_id=\"1\">привет</message>" };
    util::await_synchronously(util::diarySaveEntries(f.diary, context, { .systemPrompt = "тест" }, ASet<std::int64_t> {}));

    // the last user message is exactly the diary-save prompt
    ASSERT_EQ(f.chatContexts.size(), 1);
    EXPECT_EQ(f.chatContexts[0].last().content, before);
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
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Лиса", "", GOOD_LISA_NOTE);
        }
        return R"([{"name": "Лиса"}])";
    };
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
    f.onChat = [&](const IOpenAIChat::Params& params, const IOpenAIChat::Session&) -> AString {
        if (isDraftPrompt(params)) {
            return draftAnswer("Незнакомец", "",
                               "Он написал мне первым и спросил про встречу, потом пропал на неделю. Я пока "
                               "ничего о нём не поняла, но записала, что он умеет исчезать. Подожду дальше.");
        }
        return R"([{"name": "Незнакомец"}])";
    };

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
