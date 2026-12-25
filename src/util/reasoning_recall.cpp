#include "reasoning_recall.h"

#include "config.h"
#include "AUI/Json/Conversion.h"
#include "prompts.h"
#include "util/cosine_similarity.h"
#include "util/stop_words.h"
#include "util/tokenize.h"
#include "util/word_stems.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <ranges>

namespace {
using namespace std::chrono_literals;

constexpr std::array WINDOW_WORDS { 4u, 7u, 11u, 16u };
constexpr std::size_t OPENING_WORDS = 24;
constexpr std::size_t OPENING_STRIDE = 2;
constexpr std::size_t TAIL_STRIDE = 4;
constexpr std::size_t BATCH_SIZE = 32;
constexpr std::size_t VECTOR_CANDIDATES = 50;
constexpr std::size_t RANKED_CANDIDATES = 12;
constexpr std::size_t OPENING_CANDIDATES = 2;
constexpr std::size_t INSTRUCTED_CANDIDATES = 2;
constexpr AStringView OPENING_QUERY =
    "Instruct: Retrieve the existing diary page about the concrete subject and activity described.\nQuery: ";
constexpr double MIN_COSINE = 0.40;
constexpr double RARE_WORD_WEIGHT = 0.25;
constexpr auto SEARCH_TAIL_BUDGET = 2s;

AString collapseWhitespace(AStringView text) {
    AString result;
    bool space = false;
    for (char c : text.bytes()) {
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
            space = !result.empty();
            continue;
        }
        if (std::exchange(space, false)) {
            result += ' ';
        }
        result += c;
    }
    return result;
}

bool hasQuote(AStringView text, AStringView quote) {
    const auto normalized = collapseWhitespace(quote);
    return std::ranges::count(normalized.bytes(), ' ') >= 3 && collapseWhitespace(text).contains(normalized);
}

AFuture<AJson> verify(_<IOpenAIChat> openAI, EndpointAndModel model, AString prompt, AJson input) {
    IOpenAIChat::Session session {
        { .role = IOpenAIChat::Message::Role::USER, .content = AJson::toString(input) },
    };
    const auto answer = co_await openAI->chat(
        {
          .systemPrompt = std::move(prompt),
          .maxOutputTokens = 260,
          .config = std::move(model),
          .reasoningEffort = AString("none"),
          .temperature = 0.0f,
          .responseFormat = AJson::Object { { "type", "json_object" } },
        },
        std::move(session));
    if (answer.choices.empty() || !answer.choices.front().message.tool_calls.empty()) {
        co_return AJson::Object {};
    }
    co_return AJson::fromString(answer.choices.front().message.content);
}

}   // namespace

struct ReasoningRecall::Work {
    struct Word {
        std::size_t begin;
        std::size_t end;
    };

    struct Window {
        AString text;
        bool opening;
    };

    struct Rank {
        double semantic = -1;
        double pooled = -1;
        double rare = 0;
        double opening = -1;
        double instructed = -1;
        AString witness;
        AString openingWitness;
    };

    Work(_<IOpenAIChat> openAI, AVector<Page> pages)
      : openAI(std::move(openAI)), pages(std::move(pages)), ranks(this->pages.size()) {
        for (std::size_t i = 0; i < this->pages.size(); ++i) {
            const auto& page = this->pages[i];
            for (const auto& term : util::tokenize(util::foldCase(page.title + " " + page.text))) {
                vocabulary[term] << i;
            }
        }
    }

    void enqueue(std::size_t width) {
        const bool opening = words.size() <= OPENING_WORDS;
        if (!opening && width != 7 && width != 11) {
            return;
        }
        const auto first = words[words.size() - width].begin;
        const auto last = words.back().end;
        AString text(reasoning.bytes().substr(first, last - first));
        if (seenWindows.insert(text).second) {
            pending << Window { .text = std::move(text), .opening = opening };
            ++windows;
        }
    }

    void addWord(std::size_t end) {
        words << Word { .begin = *wordStart, .end = end };
        wordStart.reset();
        const auto stride = words.size() <= OPENING_WORDS ? OPENING_STRIDE : TAIL_STRIDE;
        for (auto width : WINDOW_WORDS) {
            if (words.size() >= width && (words.size() - width) % stride == 0) {
                enqueue(width);
            }
        }
    }

    void observeTerm(const AString& query) {
        if (!seenTerms.insert(query).second) {
            return;
        }
        ASet<std::size_t> documents;
        if (const auto exact = vocabulary.find(query); exact != vocabulary.end()) {
            documents.insert(exact->second.begin(), exact->second.end());
        }
        if (inflection) {
            for (const auto& stem : util::wordStems(query)) {
                for (auto it = vocabulary.lower_bound(stem); it != vocabulary.end() && it->first.startsWith(stem); ++it) {
                    if (util::stemContinuesWithALetter(it->first, 0, stem.size())) {
                        documents.insert(it->second.begin(), it->second.end());
                    }
                }
            }
        }
        if (!documents.empty()) {
            const auto weight = std::log1p((pages.size() - documents.size() + 0.5) / (documents.size() + 0.5));
            rareWeight += weight;
            for (auto i : documents) {
                ranks[i].rare += weight;
            }
        }
    }

    void rank(const Window& window, const std::valarray<double>& vector, bool instructed) {
        if (!instructed) {
            const auto allTerms = util::tokenize(util::foldCase(window.text));
            auto terms = allTerms;
            std::erase_if(terms, [](const AString& word) { return util::STOP_WORDS.contains(word); });
            for (const auto& term : terms.empty() ? allTerms : terms) {
                observeTerm(term);
            }
        }

        AVector<std::pair<std::size_t, double>> relevant;
        relevant.reserve(pages.size());
        for (std::size_t i = 0; i < pages.size(); ++i) {
            if (!vector.size() || pages[i].vector.size() != vector.size()) {
                continue;
            }
            const auto cosine = util::cosine_similarity(vector, pages[i].vector);
            if (!std::isfinite(cosine) || cosine < MIN_COSINE) {
                continue;
            }
            auto& score = ranks[i];
            if (window.opening) {
                if (cosine > std::max(score.opening, score.instructed)) {
                    score.openingWitness = window.text;
                }
                auto& best = instructed ? score.instructed : score.opening;
                best = std::max(best, cosine);
            }
            if (instructed) {
                continue;
            }
            relevant.emplace_back(i, cosine);
            if (cosine > score.semantic) {
                score.semantic = cosine;
                score.witness = window.text;
            }
        }
        const auto end = relevant.begin() + std::min(relevant.size(), VECTOR_CANDIDATES);
        std::partial_sort(relevant.begin(), end, relevant.end(), [](const auto& lhs, const auto& rhs) {
            return lhs.second > rhs.second;
        });
        for (auto it = relevant.begin(); it != end; ++it) {
            const auto [i, cosine] = *it;
            ranks[i].pooled = std::max(ranks[i].pooled, cosine);
        }
        searched += !instructed;
    }

    AVector<std::size_t> shortlist() const {
        AVector<std::size_t> candidates;
        for (std::size_t i = 0; i < ranks.size(); ++i) {
            if (ranks[i].pooled >= 0 || ranks[i].instructed >= 0) {
                candidates << i;
            }
        }
        AVector<std::size_t> picked;
        auto appendBest = [&](auto score, std::size_t count) {
            std::stable_sort(candidates.begin(), candidates.end(), [&](auto a, auto b) {
                return score(ranks[a]) > score(ranks[b]);
            });
            for (auto i : candidates | std::views::take(count)) {
                if (score(ranks[i]) >= 0 && !picked.contains(i)) {
                    picked << i;
                }
            }
        };
        appendBest([](const Rank& r) { return r.opening; }, OPENING_CANDIDATES);
        appendBest([](const Rank& r) { return r.instructed; }, INSTRUCTED_CANDIDATES);
        appendBest(
            [&](const Rank& r) {
                return r.pooled >= 0 ? (r.pooled + 1.) / 2. + RARE_WORD_WEIGHT * r.rare / std::max(1., rareWeight) : -1.;
            },
            RANKED_CANDIDATES);
        return picked;
    }

    _<IOpenAIChat> openAI;
    const EndpointAndModel embedding = config().embedding;
    const EndpointAndModel verifier = config().llmDiary;
    const bool inflection = config().searchInflection;
    AVector<Page> pages;
    AVector<Rank> ranks;
    AMap<AString, AVector<std::size_t>> vocabulary;
    ASet<AString> seenTerms;
    ASet<AString> seenWindows;
    ADeque<Window> pending;
    AString reasoning;
    AVector<Word> words;
    AOptional<std::size_t> wordStart;
    double rareWeight = 0;
    std::size_t windows = 0;
    std::size_t searched = 0;
    bool embeddingFailed = false;
    bool complete = false;
    bool invalidStream = false;
};

ReasoningRecall::ReasoningRecall(_<IOpenAIChat> openAI, AVector<Page> pages)
  : mWork(_new<Work>(std::move(openAI), std::move(pages))) {}

AStringView ReasoningRecall::textOf(const IOpenAIChat::Message& message) {
    return message.reasoning_content.empty() ? AStringView(message.reasoning) : AStringView(message.reasoning_content);
}

void ReasoningRecall::observe(AStringView reasoning, bool complete) {
    auto& work = *mWork;
    if (work.complete || work.embeddingFailed) {
        return;
    }
    if (!reasoning.startsWith(work.reasoning)) {
        work.complete = true;
        work.invalidStream = true;
        return;
    }
    const auto bytes = reasoning.bytes();
    const auto tail = AUtf8View(bytes.substr(work.reasoning.size()));
    work.reasoning = reasoning;
    for (auto it = tail.begin(); it != tail.end(); ++it) {
        const auto offset = std::size_t(it.data() - bytes.data());
        if (util::isWordCodepoint((*it).codepoint())) {
            if (!work.wordStart) {
                work.wordStart = offset;
            }
        } else if (work.wordStart) {
            work.addWord(offset);
        }
    }
    if (complete) {
        if (work.wordStart) {
            work.addWord(bytes.size());
        }
        for (auto width : WINDOW_WORDS) {
            if (work.words.size() >= width) {
                work.enqueue(width);
            }
        }
        work.complete = true;
    }
    if (!work.pending.empty() && (mSearch == nullptr || mSearch.hasResult())) {
        mSearch = search(mWork);
    }
}

AFuture<> ReasoningRecall::search(_<Work> work) {
    while (!work->pending.empty()) {
        AVector<AString> texts;
        AVector<Work::Window> batch;
        while (!work->pending.empty() && texts.size() + (work->pending.front().opening ? 2 : 1) <= BATCH_SIZE) {
            texts << work->pending.front().text;
            if (work->pending.front().opening) {
                texts << AString(OPENING_QUERY) + work->pending.front().text;
            }
            batch << std::move(work->pending.front());
            work->pending.pop_front();
        }
        try {
            const auto expected = texts.size();
            const auto vectors = co_await work->openAI->embeddings({ .config = work->embedding }, std::move(texts));
            if (vectors.size() != expected) {
                throw AException("Unexpected reasoning embedding count");
            }
            std::size_t i = 0;
            for (const auto& window : batch) {
                work->rank(window, vectors[i++], false);
                if (window.opening) {
                    work->rank(window, vectors[i++], true);
                }
            }
        } catch (const AException&) {
            work->embeddingFailed = true;
            co_return;
        }
    }
}

AFuture<ReasoningRecall::Result> ReasoningRecall::finish(AStringView reasoning) {
    observe(reasoning, true);
    return choose(mWork, mSearch);
}

AFuture<ReasoningRecall::Result> ReasoningRecall::choose(_<Work> work, AFuture<> search) {
    Result result { .windows = work->windows };
    if (search != nullptr) {
        try {
            co_await search.withTimeout(SEARCH_TAIL_BUDGET);
        } catch (const AException&) {
            result.searchTimedOut = true;
        }
    }
    result.searched = work->searched;
    result.embeddingFailed = work->embeddingFailed;
    if (work->invalidStream || result.embeddingFailed || result.searched == 0) {
        co_return result;
    }
    auto shortlist = work->shortlist();
    result.candidates = shortlist.size();
    result.match = co_await verifyCandidates(std::move(work), std::move(shortlist));
    co_return result;
}

AFuture<AOptional<ReasoningRecall::Match>>
ReasoningRecall::verifyCandidates(_<Work> work, AVector<std::size_t> shortlist) {
    if (shortlist.empty()) {
        co_return std::nullopt;
    }

    AStringVector reasonSpans;
    const auto spanId = [&](AStringView span) -> AOptional<std::int64_t> {
        if (!hasQuote(work->reasoning, span)) {
            return std::nullopt;
        }
        const auto found = std::ranges::find_if(reasonSpans, [&](AStringView existing) { return existing == span; });
        if (found != reasonSpans.end()) {
            return std::distance(reasonSpans.begin(), found) + 1;
        }
        reasonSpans << AString(span);
        return std::ssize(reasonSpans);
    };
    const auto end = work->words[std::min(work->words.size(), OPENING_WORDS) - 1].end;
    const auto openingSpan = spanId(AStringView(work->reasoning).substr(0, end));

    AJson::Array cards;
    AVector<AVector<std::int64_t>> cardSpans;
    for (auto i : shortlist) {
        const auto& page = work->pages[i];
        const auto& rank = work->ranks[i];
        AVector<std::int64_t> ids;
        if (openingSpan) {
            ids << *openingSpan;
        }
        for (auto witness : { AStringView(rank.openingWitness), AStringView(rank.witness) }) {
            if (const auto id = spanId(witness); id && !ids.contains(*id)) {
                ids << *id;
            }
        }
        cards << AJson(AJson::Object {
          { "title", page.title },
          { "aliases", aui::to_json(page.aliases) },
          { "excerpt", page.excerpt },
          { "span_ids", aui::to_json(ids) },
        });
        cardSpans << std::move(ids);
    }
    if (reasonSpans.empty()) {
        co_return std::nullopt;
    }

    const auto chosen = co_await verify(
        work->openAI,
        work->verifier,
        prompts().reasoningRecallVerify,
        AJson::Object {
          { "current_reasoning", work->reasoning },
          { "opening_span", openingSpan.valueOr(0) },
          { "reason_spans", aui::to_json(reasonSpans) },
          { "candidates", std::move(cards) },
        });
    if (!chosen.isObject() || !chosen.contains("lookup") || !chosen["lookup"].isBool() || !chosen["lookup"].asBool() ||
        !chosen.contains("page") || !chosen.contains("quote") || !chosen.contains("reason_span")) {
        co_return std::nullopt;
    }
    const auto title = chosen["page"].asStringOpt().valueOr("");
    const auto reasonSpan = chosen["reason_span"].asLongIntOpt().valueOr(0);
    if (title.empty() || reasonSpan <= 0) {
        co_return std::nullopt;
    }

    const auto hasTitle = [&](std::size_t index) { return work->pages[index].title == title; };
    const auto page = std::ranges::find_if(shortlist, hasTitle);
    if (page == shortlist.end() || std::ranges::count_if(shortlist, hasTitle) != 1) {
        co_return std::nullopt;
    }
    const auto& selected = work->pages[*page];
    const auto quote = chosen["quote"].asStringOpt().valueOr("");
    const auto& spans = cardSpans[std::distance(shortlist.begin(), page)];
    if (!spans.contains(reasonSpan) || !hasQuote(selected.excerpt, quote)) {
        co_return std::nullopt;
    }
    co_return Match {
        .fileName = selected.fileName,
        .excerpt = selected.excerpt,
        .quote = quote,
    };
}
