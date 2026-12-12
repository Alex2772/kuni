//
// Tests for the pages store ("cards" of people, chats and topics): the Page: piece parsing, the page file format,
// replacement semantics, the Users: line validation and the entry attachment.
//

#include "Pages.h"
#include "Diary.h"
#include "OpenAIMock.h"
#include "common.h"
#include "config.h"
#include "tools/page_common.h"
#include "util/await_synchronously.h"
#include "util/diary_save_entries.h"

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"

#include <gmock/gmock.h>

using namespace testing;

namespace {

APath makePagesDiaryDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

}   // namespace

// =====================================================================
// Pages::fromPiece – the Page: piece of the dump response
// =====================================================================

TEST(PagesUnit, PagePieceParsed) {
    auto page = Pages::fromPiece(
        "Page: Лиса\n"
        "ID: 123456789\n"
        "Aliases: Пётр Смирнов, FoxRunner\n"
        "Соседка сверху, любит кошек.\n"
        "Второй абзац.");

    ASSERT_TRUE(page.hasValue());
    EXPECT_EQ(page->title, "Лиса");
    ASSERT_TRUE(page->id.hasValue());
    EXPECT_EQ(*page->id, 123456789);
    ASSERT_EQ(page->aliases.size(), 2);
    EXPECT_EQ(page->aliases[0], "Пётр Смирнов");
    EXPECT_EQ(page->aliases[1], "FoxRunner");
    EXPECT_EQ(page->note, "Соседка сверху, любит кошек.\nВторой абзац.");
}

TEST(PagesUnit, PagePieceKeysAreCaseInsensitiveAndOptional) {
    auto page = Pages::fromPiece("Page: Курсы английского\nпросто заметка без шапки");

    ASSERT_TRUE(page.hasValue());
    EXPECT_EQ(page->title, "Курсы английского");
    EXPECT_FALSE(page->id.hasValue());
    EXPECT_TRUE(page->aliases.empty());
    EXPECT_EQ(page->note, "просто заметка без шапки");
}

TEST(PagesUnit, PagePieceWithEmptyTitleRejected) {
    EXPECT_FALSE(Pages::isPagePiece("Обычная запись про погоду за окном и кофе"));
    // a piece is a page only when the very first line is the Page: header
    EXPECT_FALSE(Pages::isPagePiece("Заметка про день.\nPage: Лиса"));
    EXPECT_TRUE(Pages::isPagePiece("Page: Лиса\nзаметка"));

    // a `Page:` header claims the piece is a page even when the title is empty...
    EXPECT_TRUE(Pages::isPagePiece("Page: \nзаметка"));
    EXPECT_TRUE(Pages::isPagePiece("Page:"));

    // ...but such a piece is rejected: it is not stored as a page nor as an entry
    EXPECT_FALSE(Pages::fromPiece("Page: \nзаметка про соседку и её хорька").hasValue());
    EXPECT_FALSE(Pages::fromPiece("Page:\nзаметка про соседку и её хорька").hasValue());
}

TEST(PagesUnit, PagePieceNonNumericIdDropped) {
    auto page = Pages::fromPiece("Page: Лиса\nID: abc123\nзаметка про соседку");

    ASSERT_TRUE(page.hasValue());
    EXPECT_FALSE(page->id.hasValue());
    EXPECT_EQ(page->note, "заметка про соседку");

    auto hugeIdPage = Pages::fromPiece("Page: Лиса\nID: 123456789012345678901234\nзаметка");
    ASSERT_TRUE(hugeIdPage.hasValue());
    EXPECT_FALSE(hugeIdPage->id.hasValue());
}

// =====================================================================
// Page file: round trip through the vault
// =====================================================================

TEST(PagesUnit, PageFileRoundTrip) {
    auto diaryDir = makePagesDiaryDir("pages_roundtrip_diary");
    Pages pages({ .diaryDir = diaryDir });
    pages.save(Pages::Page {
      .title = "Лиса",
      .id = 123456789,
      .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
      .note = "Соседка сверху.\nСм. [[Барсик]] и [[Незнакомец]].",
    });

    const auto all = pages.list();
    ASSERT_EQ(all.size(), 1);
    EXPECT_EQ(all.first().title, "Лиса");
    ASSERT_TRUE(all.first().id.hasValue());
    EXPECT_EQ(*all.first().id, 123456789);
    ASSERT_EQ(all.first().aliases.size(), 2);
    EXPECT_EQ(all.first().aliases[0], "Пётр Смирнов");
    EXPECT_EQ(all.first().aliases[1], "FoxRunner");
    EXPECT_EQ(all.first().note, "Соседка сверху.\nСм. [[Барсик]] и [[Незнакомец]].");
    EXPECT_EQ(all.first().fileName, "Лиса");

    // the file itself is a plain Obsidian note with a block-YAML frontmatter
    auto fileText = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(diaryDir / "pages" / "Лиса.md")));
    EXPECT_TRUE(fileText.contains("---\nid: 123456789\naliases:\n  - Пётр Смирнов\n  - FoxRunner\n---\n# Лиса\n"))
        << fileText;
}

TEST(PagesUnit, PageFileObsidianStyleRoundTrip) {
    auto diaryDir = makePagesDiaryDir("pages_obsidian_diary");
    Pages pages({ .diaryDir = diaryDir });
    (diaryDir / "pages").makeDirs();
    // Obsidian may reorder and quote the properties and collapse the list into flow style
    AFileOutputStream(diaryDir / "pages" / "Барсик.md")
        << "---\naliases: [Барсик, \"Кот Барсик\"]\nid: \"55\"\nmood: sleepy\n---\n# Барсик\nкот соседей";

    const auto all = pages.list();
    ASSERT_EQ(all.size(), 1);
    EXPECT_EQ(all.first().title, "Барсик");
    ASSERT_TRUE(all.first().id.hasValue());
    EXPECT_EQ(*all.first().id, 55);
    ASSERT_EQ(all.first().aliases.size(), 2);
    EXPECT_EQ(all.first().aliases[0], "Барсик");
    EXPECT_EQ(all.first().aliases[1], "Кот Барсик");
    EXPECT_EQ(all.first().note, "кот соседей");
    ASSERT_EQ(all.first().extraFrontmatter.size(), 1);
    EXPECT_EQ(all.first().extraFrontmatter[0], "mood: sleepy");

    // ...and the rewritten file keeps the user's own properties
    pages.save(all.first());
    auto rewritten = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(diaryDir / "pages" / "Барсик.md")));
    EXPECT_TRUE(rewritten.contains("mood: sleepy\n")) << rewritten;
}

TEST(PagesUnit, PageFileWithoutHeadingTakesStemAsTitle) {
    auto diaryDir = makePagesDiaryDir("pages_roundtrip_diary");
    Pages pages({ .diaryDir = diaryDir });
    (APath(diaryDir / "pages")).makeDirs();
    AFileOutputStream(diaryDir / "pages" / "Заметки.md") << "просто текст без шапки";

    const auto all = pages.list();
    ASSERT_EQ(all.size(), 1);
    EXPECT_EQ(all.first().title, "Заметки");
    EXPECT_EQ(all.first().note, "просто текст без шапки");
}

// =====================================================================
// Replacement: by title and by id
// =====================================================================

TEST(PagesUnit, PageReplacedByTitle) {
    auto diaryDir = makePagesDiaryDir("pages_replace_diary");
    Pages pages({ .diaryDir = diaryDir });
    pages.save(Pages::Page { .title = "Лиса", .id = 111, .note = "старая заметка, довольно длинная для теста" });
    pages.save(Pages::Page { .title = "Лиса", .note = "новая заметка, тоже достаточно длинная" });

    ASSERT_EQ(pages.list().size(), 1);
    EXPECT_EQ(pages.list().first().note, "новая заметка, тоже достаточно длинная");
    // the id was dropped by the new page (a page without an id is a topic page)
    EXPECT_FALSE(pages.list().first().id.hasValue());
    ASSERT_EQ((diaryDir / "pages").listDir().size(), 1);
}

TEST(PagesUnit, PageReplacedById) {
    auto diaryDir = makePagesDiaryDir("pages_replace_diary");
    Pages pages({ .diaryDir = diaryDir });
    pages.save(Pages::Page { .title = "Лиса", .id = 111, .note = "старая заметка про соседку сверху" });
    pages.save(Pages::Page { .title = "Лиса Смирнова", .id = 111, .note = "переименованная заметка про соседку" });

    ASSERT_EQ(pages.list().size(), 1);
    EXPECT_EQ(pages.list().first().title, "Лиса Смирнова");
    EXPECT_EQ(pages.list().first().note, "переименованная заметка про соседку");
    // the stale file under the old title is gone
    ASSERT_EQ((diaryDir / "pages").listDir().size(), 1);
    EXPECT_FALSE((diaryDir / "pages" / "Лиса.md").isRegularFileExists());
    EXPECT_TRUE((diaryDir / "pages" / "Лиса Смирнова.md").isRegularFileExists());
}

// =====================================================================
// Pages are not diary entries
// =====================================================================

TEST(PagesUnit, PagePieceIsNotStoredAsEntryAndNotEmbedded) {
    auto diaryDir = makePagesDiaryDir("pages_not_entries_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });

    // the page is stored without an embedding call; the regular entry below gets exactly one
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly([](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3)); });

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Page: Лиса\n"
        "ID: 123456789\n"
        "Aliases: Пётр Смирнов\n"
        "Заметка про соседку сверху и её хорька Барсика\n"
        "---\n"
        "Обычная запись про прогулку по вечернему парку и разговоры о будущем", {}));

    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().freeformBody, "Обычная запись про прогулку по вечернему парку и разговоры о будущем");

    // the page is not in the diary entry list
    diary.reload();
    ASSERT_EQ(diary.list().size(), 1);
    EXPECT_EQ(diary.list().front().freeformBody, "Обычная запись про прогулку по вечернему парку и разговоры о будущем");

    // ...but it is in the pages folder
    auto page = diary.pages().byId(123456789);
    ASSERT_TRUE(page.hasValue());
    EXPECT_EQ(page->title, "Лиса");
}

TEST(PagesUnit, PagesFolderIsNotScannedAsEntries) {
    auto diaryDir = makePagesDiaryDir("pages_not_entries_diary");
    Pages pages({ .diaryDir = diaryDir });
    pages.save(Pages::Page { .title = "Лиса", .id = 123456789, .note = "заметка про соседку сверху" });

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    // the pages subfolder is not parsed as diary entries
    EXPECT_TRUE(diary.list().empty());
}

// =====================================================================
// Users: line validation against the dumped context
// =====================================================================

TEST(PagesUnit, CollectContextIds) {
    IOpenAIChat::Session context;
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::USER,
      .content = R"(<message message_id="1" chat_id="100" sender_id="200">привет</message>)",
    };
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::ASSISTANT,
      .content = R"(<message message_id="2" chat_id="-300" sender_id="111">ответ</message>)",
    };
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::USER,
      .content = "You switched to the chat \"Группа\" in Telegram. chat_id = -300. Your own user_id = 111.",
    };

    const auto ids = util::collectContextIds(context);
    EXPECT_TRUE(ids.contains(100));
    EXPECT_TRUE(ids.contains(200));
    EXPECT_TRUE(ids.contains(111));
    EXPECT_TRUE(ids.contains(-300));
    // ids written without quotes (the open-chat line) are not counted: only the attribute forms are scanned
    EXPECT_EQ(ids.size(), 4);
}

TEST(PagesUnit, UsersLineValidatedAgainstContext) {
    IOpenAIChat::Session context;
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::USER,
      .content = R"(<message message_id="1" chat_id="100" sender_id="200">привет</message>)",
    };

    auto parsed = util::extractUsersLine("Запись про человека, которого нет в контексте, и про соседку\nUsers: 200, 999, енот",
                                         util::collectContextIds(context));
    EXPECT_EQ(parsed.body, "Запись про человека, которого нет в контексте, и про соседку");
    ASSERT_EQ(parsed.users.size(), 1);
    EXPECT_EQ(parsed.users[0], 200);
    // 999 is a numeric id that does not occur in the context: dropped; "енот" is not an id at all
    EXPECT_EQ(parsed.dropped, 1);

    // without a Users: line the piece is unchanged
    auto untouched = util::extractUsersLine("Запись без строки Users вообще и довольно длинная", {});
    EXPECT_EQ(untouched.body, "Запись без строки Users вообще и довольно длинная");
    EXPECT_TRUE(untouched.users.empty());
}

TEST(PagesUnit, UsersIdsEndUpInFrontmatter) {
    auto diaryDir = makePagesDiaryDir("pages_users_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly([](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3)); });

    IOpenAIChat::Session context;
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::USER,
      .content = R"(<message message_id="1" chat_id="100" sender_id="200">привет</message>)",
    };

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Запись про разговор с человеком из контекста, довольно длинная для теста\nUsers: 200, 999",
        util::collectContextIds(context)));

    ASSERT_EQ(entries.size(), 1);
    ASSERT_EQ(entries.front().users.size(), 1);
    EXPECT_EQ(entries.front().users[0], 200);
    EXPECT_EQ(entries.front().freeformBody, "Запись про разговор с человеком из контекста, довольно длинная для теста");

    // the users key is written as a block list and survives a reload
    auto fileText = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(
        diaryDir / (entries.front().fileStemOrId() + ".md"))));
    EXPECT_TRUE(fileText.contains("users:\n  - 200\n")) << fileText;

    Diary reloaded({ .diaryDir = diaryDir, .openAI = openAI });
    ASSERT_EQ(reloaded.list().size(), 1);
    ASSERT_EQ(reloaded.list().front().users.size(), 1);
    EXPECT_EQ(reloaded.list().front().users[0], 200);
}

TEST(PagesUnit, UsersFlowFormSurvivesObsidianRewrite) {
    auto diaryDir = makePagesDiaryDir("pages_users_flow_diary");
    (diaryDir).makeDirs();
    // Obsidian may collapse the block list into flow style and quote the values
    AFileOutputStream(diaryDir / "1739000001.md") << "---\nid: 1739000001\nusers: [200, \"-300\"]\n---\n"
                                                     "Запись о разговоре в группе, достаточно длинная для теста";

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    ASSERT_EQ(diary.list().size(), 1);
    const auto& entry = diary.list().front();
    ASSERT_EQ(entry.users.size(), 2);
    EXPECT_EQ(entry.users[0], 200);
    EXPECT_EQ(entry.users[1], -300);
    // the users key is Kuni's own: it is not preserved as an extra line
    EXPECT_TRUE(entry.extraFrontmatter.empty());
}

// =====================================================================
// Attachment: by id and by mention
// =====================================================================

TEST(PagesUnit, AttachedEntriesByIdAndByMention) {
    const Pages::Page page {
      .title = "Лиса",
      .id = 123456789,
      .aliases = AStringVector { "Пётр Смирнов" },
      .note = "соседка",
    };
    Diary::EntryEx byId {
      .id = "1739000001",
      .users = { 123456789 },
      .freeformBody = "запись не упоминает соседку вовсе, ни разу",
    };
    Diary::EntryEx byMentionNew {
      .id = "1739000002",
      .freeformBody = "Пётр Смирнов зашёл сверху без стука",
    };
    Diary::EntryEx byMentionOld {
      .id = "1739000000",
      .freeformBody = "ЛИСА опять кормит хорька соседей",   // case-insensitive mention
    };
    Diary::EntryEx unattached {
      .id = "1739000003",
      .users = { 999 },
      .freeformBody = "запись про кого-то другого и ни разу не про соседку",
    };
    std::list<Diary::EntryEx> entries { byId, byMentionNew, byMentionOld, unattached };

    const auto attached = page_tools::attachedEntries(entries, page);
    ASSERT_EQ(attached.size(), 3);
    // by id first, then by mention, newest first within the group
    EXPECT_EQ(attached[0].entry->id, "1739000001");
    EXPECT_TRUE(attached[0].byId);
    EXPECT_EQ(attached[1].entry->id, "1739000002");
    EXPECT_FALSE(attached[1].byId);
    EXPECT_EQ(attached[2].entry->id, "1739000000");
    EXPECT_FALSE(attached[2].byId);
}

// =====================================================================
// Save-time [[link]] normalization
// =====================================================================

TEST(PagesUnit, NormalizeLinksBranches) {
    auto diaryDir = makePagesDiaryDir("pages_normalize_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    diary.pages().save(Pages::Page {
      .title = "Лиса Смирнова",
      .id = 123456789,
      .aliases = {"Лиса", "Лисичка"},
      .note = "соседка сверху",
    });
    diary.save(Diary::EntryEx { .id = "1776310404", .freeformBody = "Anna moved to Prague" });
    // a digest note the model may cite
    auto digestsDir = diaryDir / "digests";
    digestsDir.makeDirs();
    AFileOutputStream(digestsDir / "digest-L1-0001 Week.md") << AString("# Week\ntext\n");

    const auto normalized = page_tools::normalizeLinks(
        diary,
        "[[Лиса Смирнова|Лиса]] upstairs; [[лиса смирнова]] is her; [[Лисичка]] says hi; [[Лисичка|прыгает]]; "
        "[[1776310404]] and [[digest-L1-0001 Week]] are notes; [[анна]] is nobody; [[Х|Х]] doubles");

    // the target is the title (up to case and spacing): the exact title, the visible word kept
    EXPECT_TRUE(normalized.contains("[[Лиса Смирнова|Лиса]] upstairs")) << normalized;
    EXPECT_TRUE(normalized.contains("[[Лиса Смирнова]] is her")) << normalized;
    // a known alias: the main page linked, the visible word as written
    EXPECT_TRUE(normalized.contains("[[Лиса Смирнова|Лисичка]] says hi")) << normalized;
    EXPECT_TRUE(normalized.contains("[[Лиса Смирнова|прыгает]]")) << normalized;
    // an entry and a digest note: untouched
    EXPECT_TRUE(normalized.contains("[[1776310404]]")) << normalized;
    EXPECT_TRUE(normalized.contains("[[digest-L1-0001 Week]]")) << normalized;
    // a name that names nothing: untouched
    EXPECT_TRUE(normalized.contains("[[анна]]")) << normalized;
    // [[X|X]] is just [[X]]
    EXPECT_TRUE(normalized.contains("[[Х]] doubles")) << normalized;
    EXPECT_FALSE(normalized.contains("Х|Х")) << normalized;

    // idempotent: normalized links normalize to themselves
    EXPECT_EQ(page_tools::normalizeLinks(diary, normalized), normalized);
}

// The alias equals the page's exact title while the target resolves through another alias or a case/spacing
// variant: the as-written [[X|X]] collapse cannot see it, but canonicalizing the target would still print
// [[Title|Title]] — the four [[X|X]] links the 30-hour full build let through (12 Dec 2026). Such a link
// becomes [[Title]]: the visible word stays what the model showed.
TEST(PagesUnit, NormalizeLinksCollapsesTitleAliasWhenTheTargetIsASpellingVariant) {
    auto diaryDir = makePagesDiaryDir("pages_normalize_title_alias_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    diary.pages().save(Pages::Page {
      .title = "Лиса Хитрюга",
      .id = 123456789,
      .aliases = {"FoxRunner", "лиса хитрюга"},
      .note = "соседка сверху",
    });

    const auto normalized = page_tools::normalizeLinks(
        diary, "[[FoxRunner|Лиса Хитрюга]] мурчит; [[лиса хитрюга|Лиса Хитрюга]] спит");

    EXPECT_TRUE(normalized.contains("[[Лиса Хитрюга]] мурчит")) << normalized;
    EXPECT_TRUE(normalized.contains("[[Лиса Хитрюга]] спит")) << normalized;
    EXPECT_FALSE(normalized.contains("|")) << normalized;

    // idempotent: normalized links normalize to themselves
    EXPECT_EQ(page_tools::normalizeLinks(diary, normalized), normalized);
}

TEST(PagesUnit, SavedEntryLinksAreNormalized) {
    auto diaryDir = makePagesDiaryDir("pages_normalize_save_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    diary.pages().save(Pages::Page {
      .title = "Лиса Смирнова",
      .id = 123456789,
      .aliases = {"Лиса"},
      .note = "соседка сверху",
    });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly([](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3)); });

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Запись про соседку: [[лиса смирнова]] опять шумит, [[Лиса|соседка]] недовольна, довольно длинная запись",
        {}));

    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().freeformBody,
              "Запись про соседку: [[Лиса Смирнова]] опять шумит, [[Лиса Смирнова|соседка]] недовольна, довольно длинная запись");
}

// =====================================================================
// Save-time linking: every bare occurrence of a page's name becomes a link, in code
// =====================================================================

namespace {

/**
 * @brief Flips `misc.linkify_page_aliases` for the test and restores the previous value on scope exit:
 *       `config()` is a process-wide singleton shared by all suites.
 */
struct AliasKnobGuard {
    bool saved = config().linkifyPageAliases;

    explicit AliasKnobGuard(bool value) { const_cast<Config&>(config()).linkifyPageAliases = value; }
    ~AliasKnobGuard() { const_cast<Config&>(config()).linkifyPageAliases = saved; }
};

}   // namespace

TEST(PagesUnit, SavedEntryBodyGetsLinksAndEmbeddingGetsVisibleText) {
    auto diaryDir = makePagesDiaryDir("pages_linkify_save_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    diary.pages().save(Pages::Page {
      .title = "Лиса",
      .id = 123456789,
      .aliases = {"Пётр Смирнов"},
      .note = "соседка сверху",
    });

    // the vector is computed from what a reader sees: the mock must receive the text without the [[…]] markup
    AVector<AString> embeddedInputs;
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)
        .WillOnce([&](auto&&, auto&& input) {
            embeddedInputs << AString(input);
            return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3));
        });

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Пётр Смирнов зашёл сверху; Лиса кормит кота. Длинная запись про вечер и про кота",
        {}));

    ASSERT_EQ(entries.size(), 1);
    // the default links titles only: the alias stays bare, the title is linked by code
    EXPECT_EQ(entries.front().freeformBody,
              "Пётр Смирнов зашёл сверху; [[Лиса]] кормит кота. Длинная запись про вечер и про кота");
    ASSERT_EQ(embeddedInputs.size(), 1);
    EXPECT_EQ(embeddedInputs.front(),
              "Пётр Смирнов зашёл сверху; Лиса кормит кота. Длинная запись про вечер и про кота");
    EXPECT_FALSE(embeddedInputs.front().contains("[[")) << embeddedInputs.front();
}

TEST(PagesUnit, SavedEntryBodyLinksAliasesWhenTheKnobAsks) {
    AliasKnobGuard guard(true);
    auto diaryDir = makePagesDiaryDir("pages_linkify_aliases_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    diary.pages().save(Pages::Page {
      .title = "Лиса",
      .id = 123456789,
      .aliases = {"Пётр Смирнов"},
      .note = "соседка сверху",
    });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly([](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3)); });

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Пётр Смирнов зашёл сверху; Лиса кормит кота. Длинная запись про вечер и про кота",
        {}));

    ASSERT_EQ(entries.size(), 1);
    // misc.linkify_page_aliases = true: the alias is wrapped too, longest candidate first
    EXPECT_EQ(entries.front().freeformBody,
              "[[Лиса|Пётр Смирнов]] зашёл сверху; [[Лиса]] кормит кота. Длинная запись про вечер и про кота");
}

TEST(PagesUnit, UsersLineIsOffTheLinkifiedBody) {
    auto diaryDir = makePagesDiaryDir("pages_linkify_users_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    diary.pages().save(Pages::Page {
      .title = "Лиса",
      .id = 123456789,
      .note = "соседка сверху",
    });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly([](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3)); });

    IOpenAIChat::Session context;
    context << IOpenAIChat::Message {
      .role = IOpenAIChat::Message::Role::USER,
      .content = R"(<message message_id="1" chat_id="100" sender_id="200">привет</message>)",
    };

    // the Users: line is extracted before the linking (it is not prose and never links); the id survives
    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Лиса опять шумит сверху, длинная запись про это самое\nUsers: 200, 999",
        util::collectContextIds(context)));

    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().freeformBody, "[[Лиса]] опять шумит сверху, длинная запись про это самое");
    ASSERT_EQ(entries.front().users.size(), 1);
    EXPECT_EQ(entries.front().users[0], 200);
}

TEST(PagesUnit, PagePieceLinksOtherPagesButNotItselfAndKeepsHeaderLines) {
    auto diaryDir = makePagesDiaryDir("pages_linkify_page_piece_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    diary.pages().save(Pages::Page {
      .title = "Белка",
      .note = "старшая сестра, живёт этажом выше",
    });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Page: Лиса\n"
        "ID: 123456789\n"
        "Aliases: Пётр Смирнов, Лисичка\n"
        "Соседка сверху, для соседей она же Лисичка. Белка помогает ей с ремонт",
        {}));

    // a page piece is not an entry
    EXPECT_TRUE(entries.empty());

    // the alias standing on the Aliases: line is not wrapped, and the page does not link itself: its own title
    // and aliases in its own note stay bare; another page's name is linked
    auto page = diary.pages().byId(123456789);
    ASSERT_TRUE(page.hasValue());
    EXPECT_EQ(page->note, "Соседка сверху, для соседей она же Лисичка. [[Белка]] помогает ей с ремонт");

    // the header lines on disk are bare: `Aliases:` keeps plain scalars, the `# <title>` heading is untouched
    const auto fileText = AString::fromUtf8(AByteBuffer::fromStream(
        AFileInputStream(diaryDir / "pages" / "Лиса.md")));
    EXPECT_TRUE(fileText.contains("aliases:\n  - Пётр Смирнов\n  - Лисичка\n")) << fileText;
    EXPECT_TRUE(fileText.contains("# Лиса\n")) << fileText;
}

// =====================================================================
// The save path journals the dump (page.written, dump.saved)
// =====================================================================

// Each page the dump writes journals page.written — created=true the first time, false when the same title is
// written again — and the dump ends with one dump.saved carrying the counters.
TEST(PagesUnit, SavePathJournalsPageWrittenAndDumpSaved) {
    MaintenanceJournalGuard guard("maintenance_log/save_path.jsonl");
    auto diaryDir = makePagesDiaryDir("pages_journal_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });

    // every saved entry costs one embedding; pages are stored without one
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(2).WillRepeatedly([](auto&&...) {
        return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3));
    });

    const AString dump =
      "Page: Лиса\n"
      "ID: 123456789\n"
      "Aliases: Пётр Смирнов\n"
      "Заметка про соседку сверху, для соседей она же Лисичка\n"
      "---\n"
      "Обычная запись про прогулку по вечернему парку и разговоры о будущем\n"
      "---\n"
      "коротко";   // a junk piece: rejected, counted in pieces_rejected

    const auto session = maintenance_log::begin("sleep");
    auto first = util::await_synchronously(util::diarySaveEntries(diary, dump, ASet<std::int64_t> {}));
    ASSERT_EQ(first.size(), 1u);

    // the same page again: an update, not a creation
    auto second = util::await_synchronously(util::diarySaveEntries(diary, dump, ASet<std::int64_t> {}));
    ASSERT_EQ(second.size(), 1u);
    maintenance_log::end(session, { .outcome = "done", .seconds = 1.0 });

    const auto lines = readMaintenanceJournal(guard.file);
    const AVector<AJson> pages = [&] {
        AVector<AJson> result;
        for (const auto& line : lines) {
            if (line["event"].asString() == "page.written") {
                result << line;
            }
        }
        return result;
    }();
    ASSERT_EQ(pages.size(), 2u);
    EXPECT_EQ(pages[0]["title"].asString(), "Лиса");
    EXPECT_EQ(pages[0]["created"].asBool(), true);
    EXPECT_EQ(pages[0]["trigger"].asString(), "dump");
    EXPECT_EQ(pages[1]["created"].asBool(), false);
    // the page links no entry here: the note names pages only
    EXPECT_EQ(pages[0]["entries_linked"].asLongInt(), 0);

    const AVector<AJson> saved = [&] {
        AVector<AJson> result;
        for (const auto& line : lines) {
            if (line["event"].asString() == "dump.saved") {
                result << line;
            }
        }
        return result;
    }();
    ASSERT_EQ(saved.size(), 2u);   // one per dump
    EXPECT_EQ(saved[0]["entries"].asLongInt(), 1);
    EXPECT_EQ(saved[0]["pages_created"].asLongInt(), 1);
    EXPECT_EQ(saved[0]["pages_updated"].asLongInt(), 0);
    EXPECT_EQ(saved[0]["pieces_rejected"].asLongInt(), 1);
    EXPECT_EQ(saved[1]["pages_created"].asLongInt(), 0);
    EXPECT_EQ(saved[1]["pages_updated"].asLongInt(), 1);
    EXPECT_EQ(saved[1]["pieces_rejected"].asLongInt(), 1);
    EXPECT_TRUE(saved[0]["seconds"].isNumber());
}
