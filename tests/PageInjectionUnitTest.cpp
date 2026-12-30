//
// Offline tests for the core chat-open page injection (page_injection::injectPages): pages are loaded by
// references and formatted the way the chat-open injection always did. The references themselves are
// resolved by the channel and tested in tests/llmui/telegram_test.cpp; their composition into the user
// message is tested in tests/WorkerDiaryInjectionTest.cpp.
//

#include <gtest/gtest.h>

#include "Pages.h"
#include "util/page_injection.h"

namespace {

APath makePagesTestDir(AStringView name) {
    auto dir = APath("test_data") / AString(name);
    if (dir.isDirectoryExists()) {
        dir.removeDirContentsRecursive();
    } else {
        dir.makeDirs();
    }
    return dir;
}

size_t occurrences(AStringView haystack, AStringView needle) {
    size_t count = 0;
    for (auto pos = haystack.find(needle); pos != AStringView::npos; pos = haystack.find(needle, pos + needle.length())) {
        ++count;
    }
    return count;
}

}   // namespace

TEST(PageInjectionTest, LoadsPageBySubjectId) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_private") });
    pages.save(Pages::Page {
      .title = "Лиса",
      .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
      .properties = { Pages::Property { .key = "id", .value = "200" } },
      .note = "Соседка сверху, любит кошек.",
    });

    // the subject (the page with the id) and the conversation's name as the by-name fallback
    const auto result = page_injection::injectPages(
        pages,
        {
          page_injection::PageById { 200 },
          page_injection::PageByName { "Пётр Смирнов" },
        },
        2000);

    EXPECT_TRUE(result.contains("<page title=\"Лиса\" id=\"200\" aliases=\"Пётр Смирнов, FoxRunner\">")) << result;
    EXPECT_TRUE(result.contains("Соседка сверху, любит кошек.")) << result;
    EXPECT_TRUE(result.contains("Use #diary_read to open this page in full.")) << result;
    // the page is loaded once: the name fallback is for pages without an id, so it loads nothing here
    EXPECT_EQ(occurrences(result, "<page "), 1u) << result;
    EXPECT_FALSE(result.contains("spoof_warning")) << result;
}

TEST(PageInjectionTest, LoadsChatAndSenderPagesByIds) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_group") });
    pages.save(Pages::Page {
      .title = "Группа Котов",
      .properties = { Pages::Property { .key = "id", .value = "-300" } },
      .note = "Группа про соседских котов." });
    pages.save(Pages::Page {
      .title = "Барсик", .properties = { Pages::Property { .key = "id", .value = "400" } }, .note = "Кот Андрея, рыжий." });
    pages.save(Pages::Page {
      .title = "Мурзик", .properties = { Pages::Property { .key = "id", .value = "500" } }, .note = "Кот с первого этажа." });
    pages.save(Pages::Page {
      .title = "Лиса",
      .properties = { Pages::Property { .key = "id", .value = "600" } },
      .note = "Хорька не имеет, в группе не пишет." });

    const auto result = page_injection::injectPages(
        pages,
        {
          page_injection::PageById { -300 },
          page_injection::PageById { 400 },
          page_injection::PageById { 500 },
          page_injection::PageByName { "Группа Котов" },
        },
        2000);

    // the chat page first, then the senders' pages in the order the references come in
    EXPECT_TRUE(result.contains("<page title=\"Группа Котов\" id=\"-300\">")) << result;
    EXPECT_TRUE(result.contains("<page title=\"Барсик\" id=\"400\">")) << result;
    EXPECT_TRUE(result.contains("<page title=\"Мурзик\" id=\"500\">")) << result;
    EXPECT_FALSE(result.contains("Лиса")) << result;
    EXPECT_LT(result.find("<page title=\"Группа Котов\""), result.find("<page title=\"Барсик\"")) << result;
    EXPECT_LT(result.find("<page title=\"Барсик\""), result.find("<page title=\"Мурзик\"")) << result;
}

TEST(PageInjectionTest, EachPageIsLoadedOnce) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_once") });
    pages.save(Pages::Page {
      .title = "Барсик", .properties = { Pages::Property { .key = "id", .value = "400" } }, .note = "Кот Андрея, рыжий." });

    const auto result = page_injection::injectPages(
        pages,
        {
          page_injection::PageById { 400 },
          page_injection::PageById { 400 },
        },
        2000);

    EXPECT_EQ(occurrences(result, "<page "), 1u) << result;
}

TEST(PageInjectionTest, BudgetTruncatesAndStops) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_budget") });
    pages.save(Pages::Page {
      .title = "Лиса",
      .properties = { Pages::Property { .key = "id", .value = "200" } },
      .note = "Соседка сверху, любит кошек и очень громко слушает музыку по вечерам и выходным дням.",
    });
    pages.save(Pages::Page {
      .title = "Барсик", .properties = { Pages::Property { .key = "id", .value = "201" } }, .note = "Рыжий кот соседей." });

    // a private chat: the subject page first, the title as the by-name fallback - the same references
    // the Telegram path resolved in the old scenario
    const auto result = page_injection::injectPages(
        pages,
        {
          page_injection::PageById { 200 },
          page_injection::PageByName { "Пётр Смирнов" },
        },
        60);

    // the first page's note is truncated to the budget, the second page (another id) does not fit anymore
    EXPECT_TRUE(result.contains("Соседка сверху, любит кошек")) << result;
    EXPECT_TRUE(result.contains("…")) << result;
    EXPECT_FALSE(result.contains("Барсик")) << result;
}

TEST(PageInjectionTest, NextPageNeedsMinNoteBudget) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_min_note") });
    pages.save(Pages::Page {
      .title = "Лиса",
      .properties = { Pages::Property { .key = "id", .value = "200" } },
      .note = "Лиса живёт этажом выше, любит кошек, кормит голубей с балкона и громко слушает музыку." });
    pages.save(Pages::Page {
      .title = "Барсик", .properties = { Pages::Property { .key = "id", .value = "201" } }, .note = "Рыжий кот соседей." });

    const auto result = page_injection::injectPages(
        pages,
        {
          page_injection::PageById { 200 },
          page_injection::PageById { 201 },
        },
        100);

    // the first note (86 codepoints) leaves less than MIN_NOTE_FOR_NEXT_PAGE (40): the next page stops
    EXPECT_TRUE(result.contains("громко слушает музыку.")) << result;
    EXPECT_FALSE(result.contains("Барсик")) << result;
}

TEST(PageInjectionTest, SwitchedOff) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_off") });
    pages.save(Pages::Page {
      .title = "Лиса", .properties = { Pages::Property { .key = "id", .value = "200" } }, .note = "Соседка сверху, любит кошек." });

    // 0 = off: no injection at all, and no spoof warning either (the id matches)
    const auto result = page_injection::injectPages(
        pages, { page_injection::PageById { 200 }, page_injection::PageByName { "Пётр Смирнов" } }, 0);
    EXPECT_TRUE(result.empty()) << result;
}

TEST(PageInjectionTest, NameFallbackForIdLessPages) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_name") });
    pages.save(Pages::Page { .title = "Курсы английского", .note = "Ходить по вторникам после работы." });

    const auto result = page_injection::injectPages(
        pages,
        {
          page_injection::PageById { -700 },
          page_injection::PageByName { "курсы английского" },   // names are matched case-insensitively
        },
        2000);

    EXPECT_TRUE(result.contains("<page title=\"Курсы английского\">")) << result;
}

TEST(PageInjectionTest, SharedNameCannotPullANamesakeIntoAConversation) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_namesakes") });
    pages.save(Pages::Page { .title = "Лис (200)", .aliases = { "Лис" },
                             .properties = { Pages::Property { .key = "id", .value = "200" } },
                             .note = "Оператор телескопа." });
    pages.save(Pages::Page { .title = "Лис (спутник)", .aliases = { "Лис" }, .note = "Спутник на орбите." });

    const auto identified = page_injection::injectPages(
        pages, { page_injection::PageById { 200 }, page_injection::PageByName { "Лис" } }, 2000);
    EXPECT_TRUE(identified.contains("Оператор телескопа"));
    EXPECT_FALSE(identified.contains("Спутник на орбите"));
    const auto unknown = page_injection::injectPages(pages, { page_injection::PageByName { "Лис" } }, 2000);
    EXPECT_FALSE(unknown.contains("<page "));
}

TEST(PageInjectionTest, SpoofWarning) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_spoof") });
    pages.save(Pages::Page {
      .title = "Лиса",
      .aliases = AStringVector { "Пётр Смирнов", "FoxRunner" },
      .properties = { Pages::Property { .key = "id", .value = "200" } },
      .note = "Соседка сверху, любит кошек.",
    });

    // the conversation's name matches the page's alias, but the account behind it is someone else
    const auto result = page_injection::injectPages(
        pages,
        {
          page_injection::PageById { 456 },
          page_injection::PageByName { "Пётр Смирнов" },
        },
        2000);

    // no page injected (no page with id 456; name matching is for pages without an id), but the warning is
    EXPECT_FALSE(result.contains("<page ")) << result;
    EXPECT_TRUE(result.contains("<spoof_warning>")) << result;
    EXPECT_TRUE(result.contains("page \"Лиса\"")) << result;
    EXPECT_TRUE(result.contains("belongs to id 200")) << result;
    EXPECT_TRUE(result.contains("this chat's id is 456")) << result;
    EXPECT_TRUE(result.contains("different account")) << result;
}

TEST(PageInjectionTest, DoesNotRepeatUnchangedPageInSharedContext) {
    Pages pages({ .diaryDir = makePagesTestDir("page_injection_context_dedup") });
    const AVector<page_injection::PageReference> refs { page_injection::PageByName { "Project" } };
    pages.save(Pages::Page { .title = "Project", .note = "First state." });
    const auto first = page_injection::injectPages(pages, refs, 2000);
    EXPECT_TRUE(first.contains("First state."));
    IOpenAIChat::Session session { IOpenAIChat::Message { .role = IOpenAIChat::Message::Role::USER,
                                                         .content = first } };
    EXPECT_TRUE(page_injection::injectPages(pages, refs, 2000, session).empty());
    pages.save(Pages::Page { .title = "Project", .note = "New state." });
    EXPECT_TRUE(page_injection::injectPages(pages, refs, 2000, session).contains("New state."));
}
