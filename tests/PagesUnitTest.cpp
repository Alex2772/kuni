//
// Tests for the pages store ("cards" of people, chats and topics): the Page: piece parsing, the page file format,
// replacement semantics, the Users: line validation and the entry attachment.
//

#include "PageResolver.h"
#include "Pages.h"
#include "Diary.h"
#include "PageStructure.h"
#include "OpenAIMock.h"
#include "common.h"
#include "config.h"
#include "tools/page_common.h"
#include "util/await_synchronously.h"
#include "util/diary_save_entries.h"
#include "util/page_injection.h"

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

TEST(PagesUnit, NestedEnvelopeIsDeferredInsteadOfWrittenToWrongPage) {
    Diary diary(Diary::Init { .diaryDir = makePagesDiaryDir("pages_nested_envelope") });
    diary.pages().create({ .title = "Alex", .note = "Existing overview." });
    const AString piece = "Page: Alex\nMode: append\n\nAlex took part.\n\n"
                          "Page: Ira\nMode: append\nID: 73\n\nIra's details belong elsewhere.";
    auto result = util::await_synchronously(util::saveDiaryDump(diary, piece, {}));
    ASSERT_EQ(result.rejectedPages.size(), 1);
    EXPECT_EQ(result.rejectedPages.first().reason, "embedded-page-write-header");
    EXPECT_EQ(diary.pages().list().first().note, "Existing overview.");
    EXPECT_TRUE(diary.list().empty());
    const AString example = "```\nPage: Example\nMode: append\nID: 73\n```";
    EXPECT_EQ(Pages::stripWriteHeaders(example), example);
}

TEST(PagesUnit, WriteBudgetCountsUnicodeAndKeepsTheOriginalOnRejection) {
    Diary diary(Diary::Init { .diaryDir = makePagesDiaryDir("pages_write_budget") });
    AString body;
    for (std::size_t i = 0; i < Pages::MAX_BODY_CODEPOINTS - 3; ++i) {
        body += "я";
    }
    diary.pages().create({ .title = "Card", .note = body });
    auto page = diary.pages().list().first();
    ASSERT_EQ(diary.pages().writeBody(page, "б", true), Pages::WriteBodyResult::WRITTEN);
    page = diary.pages().list().first();
    EXPECT_EQ(Pages::bodySize(page.note), Pages::MAX_BODY_CODEPOINTS);
    EXPECT_EQ(diary.pages().writeBody(page, "в", true), Pages::WriteBodyResult::TOO_LARGE);
    EXPECT_EQ(diary.pages().list().first().revision, page.revision);
}

TEST(PagesUnit, OrganizingPagesRetainsSourceBlocksAndLinksPhasesThroughOneTopic) {
    const Pages::Page source { .title = "Ira", .note = "Ira studies optics.\n\n"
        "Page: Alex\nMode: append\nID: 42\n\nFirst event [[Original A]].\n\nSecond event [[Original B]].", .fileName = "Ira" };
    const auto parts = page_structure::blocks(source.note);
    ASSERT_EQ(parts.size(), 3);
    const AVector<page_structure::Move> moves {
        { .title = "Discussion - beginning", .topic = "December discussion", .period = "2026",
          .summary = "How the disagreement started.", .blocks = { 1 } },
        { .title = "Discussion - resolution", .topic = "December discussion", .period = "2026",
          .summary = "How they reached agreement.",
          .topicSummary = "Ira and Eve disagreed about the lab schedule and later reached an agreement.",
          .blocks = { 2 } },
    };
    const auto result = page_structure::prepare(source, parts, moves, {});
    ASSERT_TRUE(std::holds_alternative<page_structure::Plan>(result));
    const auto& plan = std::get<page_structure::Plan>(result);
    EXPECT_TRUE(plan.overview.contains("Ira studies optics."));
    EXPECT_TRUE(plan.overview.contains("## 2026\n- [[December discussion]] — "
                                       "Ira and Eve disagreed about the lab schedule and later reached an agreement."));
    EXPECT_FALSE(plan.overview.contains("Page: Alex"));
    EXPECT_FALSE(plan.overview.contains("First event"));
    ASSERT_EQ(plan.details.size(), 3);
    EXPECT_TRUE(plan.details[0].note.contains(parts[1]));
    EXPECT_TRUE(plan.details[0].note.contains("[[Ira]]"));
    EXPECT_TRUE(plan.details[1].note.contains("[[Discussion - beginning]]"));
    EXPECT_TRUE(plan.details[1].note.contains("[[Discussion - resolution]]"));
    EXPECT_TRUE(plan.details[2].note.contains(parts[2]));

    const auto single = page_structure::prepare(source, parts, { moves.first() }, {});
    ASSERT_TRUE(std::holds_alternative<page_structure::Plan>(single));
    const auto& direct = std::get<page_structure::Plan>(single);
    ASSERT_EQ(direct.details.size(), 1);
    EXPECT_TRUE(direct.overview.contains("[[Discussion - beginning]] — How the disagreement started."));
    EXPECT_FALSE(direct.overview.contains("[[December discussion]]"));
    EXPECT_TRUE(direct.overview.contains(parts[2]));

    auto phases = moves;
    for (auto& phase : phases) {
        phase.topic = source.title;
    }
    const auto reusedIndex = page_structure::prepare(source, parts, phases, {});
    ASSERT_TRUE(std::holds_alternative<page_structure::Plan>(reusedIndex));
    const auto& split = std::get<page_structure::Plan>(reusedIndex);
    EXPECT_EQ(split.details.size(), 2);
    EXPECT_TRUE(split.overview.contains("[[Discussion - beginning]]"));
    EXPECT_TRUE(split.overview.contains("[[Discussion - resolution]]"));

    const Pages::Page withLead { .title = "Ira", .note = "Ira studies optics.\n\n"
        "Her work is based in the observatory.\n\n## December\nFirst event [[Original A]].", .fileName = "Ira" };
    const auto leadParts = page_structure::blocks(withLead.note);
    ASSERT_EQ(page_structure::introductionBlocks(leadParts), 2);
    auto moveLead = moves;
    moveLead.front().blocks = { 0 };
    const auto rejected = page_structure::prepare(withLead, leadParts, moveLead, {}, page_structure::Validation::DRAFT);
    ASSERT_TRUE(std::holds_alternative<AString>(rejected));
    EXPECT_TRUE(std::get<AString>(rejected).startsWith("introduction-must-stay"));
}

TEST(PagesUnit, PagePieceParsed) {
    auto page = Pages::fromPiece(
        "Page: Лиса\n"
        "ID: 123456789\n"
        "Aliases: Пётр Смирнов, FoxRunner\n"
        "Соседка сверху, любит кошек.\n"
        "Второй абзац.");

    ASSERT_TRUE(page.hasValue());
    EXPECT_EQ(page->title, "Лиса");
    ASSERT_TRUE(page->id().hasValue());
    EXPECT_EQ(*page->id(), 123456789);
    ASSERT_EQ(page->aliases.size(), 2);
    EXPECT_EQ(page->aliases[0], "Пётр Смирнов");
    EXPECT_EQ(page->aliases[1], "FoxRunner");
    EXPECT_EQ(page->note, "Соседка сверху, любит кошек.\nВторой абзац.");
}

TEST(PagesUnit, BoldPageDraftStaysOutOfRawEntries) {
    auto diaryDir = makePagesDiaryDir("bold_page_draft_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary, "**Page: Ira's workshop**\nA page draft with enough text to become an ordinary entry."));
    EXPECT_TRUE(entries.empty());
    ASSERT_EQ(diary.pages().list().size(), 1);
    EXPECT_EQ(diary.pages().list().front().title, "Ira's workshop");
}

TEST(PagesUnit, VerifiedMailCorrectionSurvivesReopeningAndUsesSubjectId) {
    auto diaryDir = makePagesDiaryDir("mail_correction_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);
    const AString note = "Ira plays the violin. Ira restores old clocks.";
    diary.pages().save({ .title = "Ira", .properties = { { "id", "200" } }, .note = note });
    diary.pages().save({ .title = "Ira from the chess club", .aliases = { "Ira" },
                         .properties = { { "id", "201" } }, .note = note });
    const auto originalPage = AByteBuffer::fromStream(AFileInputStream(diaryDir / "pages" / "Ira.md"));
    const AString good =
        R"(Correction: {"page_id":200,"source":"mail:letter-7","old":"Ira plays the violin.","quote":"I don't play the violin."})";
    const AString wrongSubject =
        R"(Correction: {"page_id":201,"source":"mail:letter-7","old":"Ira plays the violin.","quote":"I don't play the violin."})";
    const AString inventedQuote =
        R"(Correction: {"page_id":200,"source":"mail:letter-7","old":"Ira plays the violin.","quote":"I play the piano."})";
    const AString missingSpan =
        R"(Correction: {"page_id":200,"source":"mail:letter-7","old":"Ira plays the flute.","quote":"I don't play the violin."})";
    int calls = 0;
    const memory_update::SourceChannel mail {
      .verify = [&](const memory_update::Update& correction) {
          ++calls;
          return AFuture<bool>::fromValue(correction.source == "mail:letter-7" && correction.pageId == 200 &&
                                         correction.quote == "I don't play the violin.");
      },
    };
    const AString attemptedRewrite = "Page: Ira\nID: 200\nIra plays the piano.";
    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary, attemptedRewrite + "\n---\n" + wrongSubject + "\n---\n" + inventedQuote + "\n---\n" +
                   missingSpan + "\n---\n" + good + "\n---\n" + good,
        {}, {}, mail));
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(calls, 3);
    EXPECT_EQ(AByteBuffer::fromStream(AFileInputStream(diaryDir / "pages" / "Ira.md")), originalPage);

    Diary reopened({ .diaryDir = diaryDir, .openAI = openAI });
    ASSERT_EQ(reopened.updatesForSubject(200).size(), 1);
    EXPECT_TRUE(reopened.updatesForSubject(201).empty());
    EXPECT_TRUE(util::await_synchronously(util::diarySaveEntries(reopened, good, {}, {}, mail)).empty());
    EXPECT_EQ(calls, 3);

    const auto originalSubject =
        page_injection::injectPages(reopened.pages(), { page_injection::PageById { 200 } }, 1'000);
    EXPECT_TRUE(originalSubject.contains("I don't play the violin."));
    EXPECT_TRUE(originalSubject.contains("Ira restores old clocks."));
    EXPECT_FALSE(originalSubject.contains("Ira plays the violin."));
    const auto selectedPage = reopened.pages().byId(200);
    ASSERT_TRUE(selectedPage);
    const auto fullPage = page_tools::renderPageFull(reopened, *selectedPage);
    EXPECT_TRUE(fullPage.contains("I don't play the violin."));
    EXPECT_FALSE(fullPage.contains("Ira plays the violin."));
    const auto namesake = page_injection::injectPages(
        reopened.pages(), { page_injection::PageById { 201 }, page_injection::PageByName { "Ira" } }, 1'000);
    EXPECT_TRUE(namesake.contains("Ira plays the violin."));
    EXPECT_FALSE(namesake.contains("I don't play the violin."));
}

TEST(PagesUnit, PagePieceKeysAreCaseInsensitiveAndOptional) {
    auto page = Pages::fromPiece("Page: Курсы английского\nпросто заметка без шапки");

    ASSERT_TRUE(page.hasValue());
    EXPECT_EQ(page->title, "Курсы английского");
    EXPECT_FALSE(page->id().hasValue());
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
    EXPECT_FALSE(page->id().hasValue());
    EXPECT_EQ(page->note, "заметка про соседку");

    auto hugeIdPage = Pages::fromPiece("Page: Лиса\nID: 123456789012345678901234\nзаметка");
    ASSERT_TRUE(hugeIdPage.hasValue());
    EXPECT_FALSE(hugeIdPage->id().hasValue());
}

// =====================================================================
// Page file: round trip through the vault
// =====================================================================

TEST(PagesUnit, PageFileRoundTrip) {
    auto diaryDir = makePagesDiaryDir("pages_roundtrip_diary");
    Pages pages({ .diaryDir = diaryDir });
    pages.save(Pages::Page {
      .title = "Лиса",
      .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
      .note = "Соседка сверху.\nСм. [[Барсик]] и [[Незнакомец]].",
    });

    const auto all = pages.list();
    ASSERT_EQ(all.size(), 1);
    EXPECT_EQ(all.first().title, "Лиса");
    ASSERT_TRUE(all.first().id().hasValue());
    EXPECT_EQ(*all.first().id(), 123456789);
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
    ASSERT_TRUE(all.first().id().hasValue());
    EXPECT_EQ(*all.first().id(), 55);
    ASSERT_EQ(all.first().aliases.size(), 2);
    EXPECT_EQ(all.first().aliases[0], "Барсик");
    EXPECT_EQ(all.first().aliases[1], "Кот Барсик");
    EXPECT_EQ(all.first().note, "кот соседей");
    // id is a property too, as Obsidian wrote it (quoted); mood is a custom one, as written
    ASSERT_EQ(all.first().properties.size(), 2);
    EXPECT_EQ(all.first().properties[0].key, "id");
    EXPECT_EQ(all.first().properties[0].value, "\"55\"");
    EXPECT_EQ(all.first().properties[1].key, "mood");
    EXPECT_EQ(all.first().properties[1].value, "sleepy");

    // ...and the rewritten file keeps the user's own properties, byte for byte
    pages.save(all.first());
    auto rewritten = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(diaryDir / "pages" / "Барсик.md")));
    EXPECT_TRUE(rewritten.contains("mood: sleepy\n")) << rewritten;
    EXPECT_TRUE(rewritten.contains("id: \"55\"\n")) << rewritten;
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
// A page piece carries its frontmatter properties
// =====================================================================

TEST(PagesUnit, PagePieceCarriesCustomProperties) {
    auto page = Pages::fromPiece("Page: Лиса\n"
                                 "id: 123456789\n"
                                 "color: рыжая\n"
                                 "listeners: Пётр Смирнов, FoxRunner\n"
                                 "Aliases: Лисичка\n"
                                 "Соседка сверху, любит кошек.");

    ASSERT_TRUE(page.hasValue());
    // id and aliases are ordinary keys: id lands among the properties, aliases feed the interpreted list
    EXPECT_EQ(*page->id(), 123456789);
    ASSERT_EQ(page->aliases.size(), 1);
    EXPECT_EQ(page->aliases.first(), "Лисичка");
    // custom properties in order, values as written; the comma value becomes a list on disk
    ASSERT_EQ(page->properties.size(), 3);
    EXPECT_EQ(page->properties[0].key, "id");
    EXPECT_EQ(page->properties[1].key, "color");
    EXPECT_EQ(page->properties[1].value, "рыжая");
    EXPECT_EQ(page->properties[2].key, "listeners");
    EXPECT_EQ(page->properties[2].value, "Пётр Смирнов, FoxRunner");
    EXPECT_EQ(page->property("COLOR"), "рыжая");   // lookups are case-insensitive

    const auto text = Pages::serialize(*page);
    EXPECT_TRUE(text.contains("id: 123456789\n")) << text;
    EXPECT_TRUE(text.contains("color: рыжая\n")) << text;
    EXPECT_TRUE(text.contains("listeners: [Пётр Смирнов, FoxRunner]\n")) << text;
    EXPECT_TRUE(text.contains("aliases:\n  - Лисичка\n")) << text;

    // the file round-trips: parse what was written, read the same properties
    const auto reparsed = Pages::parseFile("Лиса", text);
    EXPECT_EQ(reparsed.property("color"), "рыжая");
    EXPECT_EQ(reparsed.property("listeners"), "[Пётр Смирнов, FoxRunner]");
    EXPECT_EQ(*reparsed.id(), 123456789);
}

TEST(PagesUnit, PagePiecePropertyBlockEndsAtTheFirstNoteLine) {
    // the note's first line carries no ASCII-word key: the property block ends there, and a later
    // `key: value`-looking line stays in the note
    auto page = Pages::fromPiece("Page: Лиса\n"
                                 "id: 5\n"
                                 "Понедельник: встреча с соседкой\n"
                                 "цвет: рыжий\n"
                                 "конец записи");

    ASSERT_TRUE(page.hasValue());
    ASSERT_EQ(page->properties.size(), 1);
    EXPECT_EQ(page->properties[0].key, "id");
    EXPECT_EQ(page->note, "Понедельник: встреча с соседкой\nцвет: рыжий\nконец записи");
}

TEST(PagesUnit, PageReplaceMergesProperties) {
    auto diaryDir = makePagesDiaryDir("pages_properties_merge_diary");
    Pages pages({ .diaryDir = diaryDir });

    const auto piece = Pages::fromPiece("Page: Лиса\n"
                                        "id: 111\n"
                                        "color: рыжая\n"
                                        "listeners: Пётр Смирнов, Белка\n"
                                        "старая заметка, довольно длинная для теста");
    pages.save(*piece);

    // the rewrite mentions color (replaces), empties listeners (removes), does not mention id (kept)
    const auto rewrite = Pages::fromPiece("Page: Лиса\n"
                                          "color: белая\n"
                                          "listeners:\n"
                                          "новая заметка, тоже достаточно длинная");
    ASSERT_TRUE(rewrite.hasValue());
    pages.save(*rewrite);

    const auto all = pages.list();
    ASSERT_EQ(all.size(), 1);
    EXPECT_EQ(all.first().note, "новая заметка, тоже достаточно длинная");
    // id: not mentioned by the piece, keeps its old value; color: replaced; listeners: removed
    EXPECT_EQ(*all.first().id(), 111);
    EXPECT_EQ(all.first().property("color"), "белая");
    EXPECT_FALSE(all.first().property("listeners").hasValue());
    ASSERT_EQ(all.first().properties.size(), 2);
}

TEST(PagesUnit, HandEditedListsSurviveAReplace) {
    auto diaryDir = makePagesDiaryDir("pages_properties_lists_diary");
    Pages pages({ .diaryDir = diaryDir });
    (diaryDir / "pages").makeDirs();

    // Obsidian block style, as a hand writes it
    AFileOutputStream(diaryDir / "pages" / "Лиса.md")
        << "---\nid: \"55\"\nlisteners:\n  - Пётр Смирнов\n  - Белка\nmood: тихое\n---\n# Лиса\nсоседка";

    const auto all = pages.list();
    ASSERT_EQ(all.size(), 1);
    // the block list is read as the same list of items, in the flow form
    EXPECT_EQ(all.first().property("listeners"), "[Пётр Смирнов, Белка]");
    EXPECT_EQ(all.first().property("mood"), "тихое");

    // a rewrite that does not mention the custom properties keeps them; the flow value round-trips
    pages.save(Pages::Page { .title = "Лиса", .note = "переписанная соседка, тоже достаточно длинная" });
    const auto rewritten =
      AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(diaryDir / "pages" / "Лиса.md")));
    EXPECT_TRUE(rewritten.contains("listeners: [Пётр Смирнов, Белка]\n")) << rewritten;
    EXPECT_TRUE(rewritten.contains("mood: тихое\n")) << rewritten;
    EXPECT_TRUE(rewritten.contains("id: \"55\"\n")) << rewritten;   // byte for byte, as Obsidian wrote it
    EXPECT_TRUE(rewritten.contains("# Лиса\nпереписанная соседка")) << rewritten;
}

// =====================================================================
// Replacement: by title and by id
// =====================================================================

TEST(PagesUnit, PageReplacedByTitle) {
    auto diaryDir = makePagesDiaryDir("pages_replace_diary");
    Pages pages({ .diaryDir = diaryDir });
    pages.save(Pages::Page { .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "111" } }, .note = "старая заметка, довольно длинная для теста" });
    pages.save(Pages::Page { .title = "Лиса", .note = "новая заметка, тоже достаточно длинная" });

    ASSERT_EQ(pages.list().size(), 1);
    EXPECT_EQ(pages.list().first().note, "новая заметка, тоже достаточно длинная");
    // the new piece does not mention id: the property keeps its old value, and the page stays keyed
    ASSERT_TRUE(pages.list().first().id().hasValue());
    EXPECT_EQ(*pages.list().first().id(), 111);
    ASSERT_EQ((diaryDir / "pages").listDir().size(), 1);
}

TEST(PagesUnit, PageReplacedById) {
    auto diaryDir = makePagesDiaryDir("pages_replace_diary");
    Pages pages({ .diaryDir = diaryDir });
    pages.save(Pages::Page { .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "111" } }, .note = "старая заметка про соседку сверху" });
    pages.save(Pages::Page { .title = "Лиса Смирнова", .properties = { Pages::Property { .key = "id", .value = "111" } }, .note = "переименованная заметка про соседку" });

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
    pages.save(Pages::Page { .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "123456789" } }, .note = "заметка про соседку сверху" });

    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    // the pages subfolder is not parsed as diary entries
    EXPECT_TRUE(diary.list().empty());
}

// =====================================================================
// Users: line validation against the dumped context
// =====================================================================

TEST(PagesUnit, UsersLineValidatedAgainstContext) {
    // the ids arrive as a plain set: the save path knows nothing about where the numbers come from
    const ASet<std::int64_t> contextIds = { 100, 200, 111, -300 };

    auto parsed = util::extractUsersLine("Запись про человека, которого нет в контексте, и про соседку\nUsers: 200, 999, енот",
                                         contextIds);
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

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Запись про разговор с человеком из контекста, довольно длинная для теста\nUsers: 200, 999",
        ASet<std::int64_t> { 200 }));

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
      .aliases = AStringVector { "Пётр Смирнов" },
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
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
      .aliases = {"Лиса", "Лисичка"},
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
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
      .aliases = {"FoxRunner", "лиса хитрюга"},
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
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
      .aliases = {"Лиса"},
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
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
      .aliases = {"Пётр Смирнов"},
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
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
      .aliases = {"Пётр Смирнов"},
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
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
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
      .note = "соседка сверху",
    });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_))
        .Times(1)
        .WillRepeatedly([](auto&&...) { return AFuture<std::valarray<double>>(std::valarray<double>(0.0, 3)); });

    // the Users: line is extracted before the linking (it is not prose and never links); the id survives
    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Лиса опять шумит сверху, длинная запись про это самое\nUsers: 200, 999",
        ASet<std::int64_t> { 200 }));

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
// A name belongs to one page: the alias collision rule
// =====================================================================

// The first page to claim a name keeps it: a piece's alias that folds onto another page's title or alias is
// dropped, logged and journaled (dropped_aliases on page.written). A rewrite does not collide with itself,
// and the page's own title among its aliases is harmless.
TEST(PagesUnit, PagePieceLosesAliasesClaimedByOtherPages) {
    MaintenanceJournalGuard guard("pages_alias_collision.jsonl");
    auto diaryDir = makePagesDiaryDir("pages_alias_collision_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);
    diary.pages().save(Pages::Page {
      .title = "Белка",
      .aliases = AStringVector { "Белочка" },
      .note = "старшая сестра, живёт этажом выше",
    });

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Page: Лиса\n"
        "ID: 123456789\n"
        "Aliases: Белка, белочка, Пётр Смирнов\n"
        "Соседка сверху, для соседей она же Лисичка. Белка помогает ей с ремонтом.",
        {}));

    EXPECT_EQ(entries.size(), 0);   // a page piece, not an entry
    const auto all = diary.pages().list();
    ASSERT_EQ(all.size(), 2);
    const auto& lisa = *std::find_if(all.begin(), all.end(), [](const auto& p) { return p.title == "Лиса"; });
    // Белка collides with the other page's title, белочка (folded) with its alias: both dropped
    ASSERT_EQ(lisa.aliases.size(), 1);
    EXPECT_EQ(lisa.aliases.first(), "Пётр Смирнов");

    const auto written = [&] {
        for (const auto& line : readMaintenanceJournal(guard.file)) {
            if (line["event"].asString() == "page.written") {
                return line;
            }
        }
        return AJson();
    }();
    ASSERT_EQ(written["title"].asString(), "Лиса");
    const auto dropped = written["dropped_aliases"].asArray();
    ASSERT_EQ(dropped.size(), 2);
    EXPECT_EQ(dropped[0].asString(), "Белка");
    EXPECT_EQ(dropped[1].asString(), "белочка");
}

TEST(PagesUnit, ExistingPageDraftWithoutModeCannotEraseIDAndAliases) {
    MaintenanceJournalGuard guard("pages_alias_rewrite.jsonl");
    auto diaryDir = makePagesDiaryDir("pages_alias_rewrite_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);
    diary.pages().save(Pages::Page {
      .title = "Лиса",
      .aliases = AStringVector { "Лисичка" },
      .properties = { Pages::Property { .key = "id", .value = "123456789" } },
      .note = "соседка сверху",
    });

    const auto path = diaryDir / "pages" / "Лиса.md";
    const auto before = AByteBuffer::fromStream(AFileInputStream(path));
    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Page: Лиса\n"
        "ID:\n"
        "Aliases:\n"
        "Недостаточно информации для полноценной страницы. Пропускаю.",
        {}));

    EXPECT_EQ(entries.size(), 0);
    EXPECT_EQ(AByteBuffer::fromStream(AFileInputStream(path)), before);
    bool rejected = false;
    for (const auto& line : readMaintenanceJournal(guard.file)) {
        rejected |= line["event"].asString() == "page.write_rejected" &&
                    line["reason"].asString() == "existing-page-requires-append-or-full-overwrite";
    }
    EXPECT_TRUE(rejected);
}

TEST(PagesUnit, AppendPreservesRawMarkdownAndIsIdempotent) {
    auto dir = makePagesDiaryDir("pages_append_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = dir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);
    diary.pages().directory().makeDirs();
    const auto path = diary.pages().directory() / "Ira.md";
    const AString before = "---\nid: 200\naliases: [Ira, Rina]\nextra:\n  - value\n---\n# Ira\nOld memory.\n";
    AFileOutputStream(path) << before;
    const AString append = "Page: Ira\nMode: append\nID: 200\n\n"
                           "Ira restores clocks. [[Workshop log]]";
    util::await_synchronously(util::diarySaveEntries(diary, append));
    util::await_synchronously(util::diarySaveEntries(diary, append));
    util::await_synchronously(util::diarySaveEntries(diary, "Page: Ira\nMode: append\nID: 201\n\nWrong person."));
    util::await_synchronously(util::diarySaveEntries(diary,
        "Page: Ira\nMode: append\nID: 200\nAliases: Someone else\n\nDraft with altered aliases."));
    const auto after = AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
    EXPECT_EQ(after, before + "\nIra restores clocks. [[Workshop log]]\n");
}

TEST(PagesUnit, FullOverwriteNeedsAGeneratedPageAndACompleteReadOfItsCurrentRevision) {
    auto dir = makePagesDiaryDir("pages_full_overwrite_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = dir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);
    diary.pages().directory().makeDirs();
    const auto path = diary.pages().directory() / "Clockwork.md";
    const AString header = "---\naliases: [Workshop]\nextra:\n  - value\n---\n# Clockwork\n";
    AFileOutputStream(path) << header + "Old generated body.\n";
    auto contents = [&] { return AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path))); };
    auto draft = [](const Pages::Page& page) {
        return "Page: Clockwork\nMode: full-overwrite\nRevision: {}\n\nThe full revised body."_format(page.revision);
    };
    const auto read = [&](const Pages::Page& page) {
        IOpenAIChat::Session session;
        session << IOpenAIChat::Message {
            .role = IOpenAIChat::Message::Role::ASSISTANT,
            .tool_calls = { { .id = "read-page", .function = { .name = "diary_read" } } },
        };
        session << IOpenAIChat::Message {
            .role = IOpenAIChat::Message::Role::TOOL,
            .content = page_tools::renderPageFull(diary, page),
            .tool_call_id = "read-page",
        };
        return page_edits::readRevisions(session);
    };
    const auto execute = [&](AString piece, ASet<AString> revisions = {}) {
        util::await_synchronously(util::diarySaveEntries(diary, std::move(piece), {}, {}, {}, std::move(revisions)));
    };

    const auto original = diary.pages().list().first();
    const auto readOriginal = read(original);
    ASSERT_TRUE(readOriginal.contains(original.revision));
    execute(draft(original), readOriginal);   // hand-made
    EXPECT_EQ(contents(), header + "Old generated body.\n");

    page_lifecycle::State state;
    state.pages["clockwork"] = { .title = original.title,
        .ownedBodyFp = page_lifecycle::bodyFingerprint(original.note) };
    page_lifecycle::saveState(dir, state);
    execute(draft(original));  // knows the token, but the page was not read
    EXPECT_EQ(contents(), header + "Old generated body.\n");
    execute(draft(original), readOriginal);
    EXPECT_EQ(contents(), header + "The full revised body.\n");
    EXPECT_EQ(page_lifecycle::readState(dir).pages.at("clockwork").ownedBodyFp,
              page_lifecycle::bodyFingerprint("The full revised body."));

    const auto replaced = diary.pages().list().first();
    execute(draft(original).replacedAll("The full revised body.", "Stale edit."), readOriginal);
    EXPECT_EQ(contents(), header + "The full revised body.\n");
    AFileOutputStream(path) << header + "The owner changed the body.\n";
    const auto edited = diary.pages().list().first();
    ASSERT_NE(replaced.revision, edited.revision);
    execute(draft(edited), read(edited));
    EXPECT_EQ(contents(), header + "The owner changed the body.\n");
}

TEST(PagesUnit, OwnTitleAmongAliasesIsHarmless) {
    MaintenanceJournalGuard guard("pages_alias_own_title.jsonl");
    auto diaryDir = makePagesDiaryDir("pages_alias_own_title_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Page: Лиса\n"
        "Aliases: Лиса, FoxRunner\n"
        "Соседка сверху, довольно длинная заметка про неё и про кошек.",
        {}));

    EXPECT_EQ(entries.size(), 0);
    const auto all = diary.pages().list();
    ASSERT_EQ(all.size(), 1);
    ASSERT_EQ(all.first().aliases.size(), 2);
    EXPECT_EQ(all.first().aliases[0], "Лиса");
    EXPECT_EQ(all.first().aliases[1], "FoxRunner");
    bool anyDropped = false;
    for (const auto& line : readMaintenanceJournal(guard.file)) {
        anyDropped |= line.contains("dropped_aliases");
    }
    EXPECT_FALSE(anyDropped);
}

TEST(PagesUnit, FirstPageToClaimKeepsTheName) {
    MaintenanceJournalGuard guard("pages_alias_first_claim.jsonl");
    auto diaryDir = makePagesDiaryDir("pages_alias_first_claim_diary");
    auto openAI = _new<OpenAIMock>();
    Diary diary({ .diaryDir = diaryDir, .openAI = openAI });
    EXPECT_CALL(*openAI, embedding(testing::_, testing::_)).Times(0);

    // one dump, two pieces: Лиса claims FoxRunner first, Белка loses it
    auto entries = util::await_synchronously(util::diarySaveEntries(
        diary,
        "Page: Лиса\n"
        "Aliases: FoxRunner\n"
        "Соседка сверху, довольно длинная заметка про неё и про кошек.\n"
        "---\n"
        "Page: Белка\n"
        "Aliases: FoxRunner\n"
        "Старшая сестра, довольно длинная заметка про неё и про орехи.",
        {}));

    EXPECT_EQ(entries.size(), 0);
    const auto all = diary.pages().list();
    ASSERT_EQ(all.size(), 2);
    const auto& lisa = *std::find_if(all.begin(), all.end(), [](const auto& p) { return p.title == "Лиса"; });
    const auto& squirrel = *std::find_if(all.begin(), all.end(), [](const auto& p) { return p.title == "Белка"; });
    ASSERT_EQ(lisa.aliases.size(), 1);
    EXPECT_EQ(lisa.aliases.first(), "FoxRunner");
    EXPECT_TRUE(squirrel.aliases.empty());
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

    const AString secondDump =
      "Page: Лиса\nMode: append\nID: 123456789\n\nЕщё она рисует акварелью.\n"
      "---\n"
      "Обычная запись про прогулку по вечернему парку и разговоры о будущем\n"
      "---\n"
      "коротко";
    auto second = util::await_synchronously(util::diarySaveEntries(diary, secondDump, ASet<std::int64_t> {}));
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

TEST(PagesUnit, AmbiguousAliasesDoNotAttachAnIdentityToAnotherPage) {
    const AVector<Pages::Page> pages {
        { .title = "River", .aliases = { "Painter (@brush)" } },
        { .title = "Painter (42)", .aliases = { "Painter", "@brush" },
          .properties = { { .key = "id", .value = "42" } } },
        { .title = "Studio", .aliases = { "workshop" } },
    };
    const PageResolver resolver(pages);
    EXPECT_TRUE(resolver.ambiguous("Painter"));
    EXPECT_TRUE(resolver.hasQualifiedName("Painter"));
    EXPECT_FALSE(resolver.resolve("Painter"));
    ASSERT_TRUE(resolver.resolve("Painter", 42));
    EXPECT_EQ(*resolver.resolve("Painter", 42), 1);
    EXPECT_FALSE(resolver.resolve("Painter", 43));
    const auto checked = resolver.check("[[River|Painter]] [[@brush]] [[workshop]] [[unlisted]]");
    EXPECT_EQ(checked.conflicts.size(), 1);
    EXPECT_EQ(checked.text, "Painter [[Painter (42)|@brush]] [[Studio|workshop]] [[unlisted]]");
}
