#pragma once

#include <AUI/Common/ASet.h>
#include <AUI/Common/AString.h>

#include "util/fold_case.h"

#include <string_view>

namespace util {

/**
 * @brief Words that name no subject.
 * @details
 * One list for every "is this word a name" question: the diary query's keyword boost keeps only the tokens that
 * name something (`subjectTokens` in Diary.cpp), and the page lifecycle's entity pass drops the spellings that
 * consist of such words alone — an extraction answer that lists «мне» must not turn a pronoun into a spelling and
 * then an alias of somebody's page (the smoke of 11 Dec 2026 produced «мной» and «мне» as aliases of the
 * character's own page). Compared case-folded ({@link util::foldCase}), so «Кто» and "Me" match; the list is
 * stored folded. The pronoun case forms (Russian and English) were added for the entity pass: the query never
 * needed «меня» as a separate token, the pass does.
 */
inline const ASet<AString> STOP_WORDS = {
    // question words and demonstratives
    "кто",    "чего",   "чем",    "кого",  "кому",  "кем",   "что",  "как",  "какой", "какая", "какое", "какие", "где",
    "куда",   "когда",  "почему", "зачем", "это",   "этот",  "эта",  "эти",  "этим",  "тем",   "том",   "так",   "такой",
    "такая",  "такое",  "такие",  "про",   "this",  "that",  "these", "those", "what", "who",  "whom",  "whose", "which",
    "where",  "when",   "why",    "how",   "about",

    // personal pronouns, all the case forms (the н- forms stand after prepositions)
    "я",      "меня",   "меня́",  "мне",   "мной",  "мною",  "ты",   "тебя", "тебе",  "тобой",  "тобою",
    "он",     "оно",    "его",    "него",  "ему",   "нему",  "им",   "ним",  "нём",   "она",    "её",    "ее",    "ней",
    "ей",     "ею",     "мы",     "нас",   "нам",   "нами",  "вы",   "вас",  "вам",   "вами",   "они",   "их",    "них",
    "ими",    "себя",   "себе",   "собой", "собою",

    // possessive pronouns
    "мой",    "моя",    "моё",    "мое",   "мои",   "наш",   "наша", "ваш",  "ваша",  "твой",   "твоя",  "свой",  "свои",

    // English function words
    "i",      "me",     "my",     "mine",  "myself", "you",  "your", "yours", "yourself", "he",  "him",   "his",
    "himself", "she",   "her",    "hers",  "herself", "it",  "its",  "itself", "we",     "us",   "our",   "ours",
    "ourselves", "they", "them",  "their", "theirs", "themselves",

    // English service words the queries are made of
    "the",    "a",      "an",     "is",    "are",   "was",   "were", "do",   "does",  "did",
};

/**
 * @brief True when the name names nothing: every word of it is a function word, or there is no word at all.
 * @details
 * The words are runs of letters and digits of any alphabet (a continuation byte of a multi-byte UTF-8 sequence
 * counts as a letter). A name that merely *contains* such a word is a name: «министр мне» stays, «мне» goes.
 */
inline bool isOnlyFunctionWords(AStringView name) {
    const auto bytes = AStringView(name).bytes();
    std::size_t start = std::string_view::npos;
    for (std::size_t i = 0; i <= bytes.size(); ++i) {
        const auto byte = i < bytes.size() ? static_cast<unsigned char>(bytes[i]) : 0;
        const bool wordByte = i < bytes.size() && (byte >= 0x80 || (byte >= 'a' && byte <= 'z') ||
                                                   (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9'));
        if (wordByte && start == std::string_view::npos) {
            start = i;
        } else if (!wordByte && start != std::string_view::npos) {
            if (!STOP_WORDS.contains(foldCase(AStringView(bytes.substr(start, i - start))))) {
                return false;   // a word of its own: a name
            }
            start = std::string_view::npos;
        }
    }
    return true;   // every word was a function word — and a name with no word at all names nothing either
}

}   // namespace util
