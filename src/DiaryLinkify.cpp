//
// DiaryLinkify: the `kuni diary-linkify` migration — the save-time linking applied to the notes that already
// exist. See DiaryLinkify.h.
//

#include "DiaryLinkify.h"

#include "Digests.h"
#include "Pages.h"
#include "config.h"
#include "tools/page_common.h"
#include "util/frontmatter.h"

#include "AUI/Common/AByteBuffer.h"
#include "AUI/Common/AMap.h"
#include "AUI/Common/AOptional.h"
#include "AUI/Common/ASet.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"

#include <algorithm>
#include <chrono>

namespace diary_linkify {

namespace {

constexpr std::size_t TOP_FORMS = 5;
constexpr std::size_t MIN_STEM_CODEPOINTS = 3;

/**
 * @brief The note as bytes.
 */
AString readNote(const APath& path) {
    return AString::fromUtf8(AByteBuffer::fromStream(AFileInputStream(path)));
}

/**
 * @brief Offset where the note body starts: right behind the frontmatter block, 0 when there is none.
 * @details
 * The frontmatter (the opening delimiters and blank lines included) is the untouched prefix of the note, whatever
 * format the header has: the block YAML of a migrated entry, the legacy one-line JSON, a page's or a hand-added
 * digest frontmatter. The offset rides on the view the tolerant reader returns, so the prefix bytes are exact.
 */
std::size_t bodyOffsetOf(AStringView text) {
    if (auto fm = util::findFrontmatter(text)) {
        return std::size_t(fm->body.data() - text.bytes().data());
    }
    return 0;
}

/**
 * @brief End of the title heading of a note body: behind the newline of the first non-blank line that starts with
 *       `#`, within `[from, to)`.
 * @details
 * Returns `from` when the body opens with prose (a hand-written page or digest without a heading): nothing counts
 * as the heading then, the whole body is prose.
 */
std::size_t titleHeadingEnd(AStringView text, std::size_t from, std::size_t to) {
    for (auto pos = from; pos < to;) {
        const auto eol = text.find('\n', pos);
        const auto lineEnd = eol == std::string_view::npos || eol > to ? to : eol;
        const auto line = util::stripCarriageReturn(text.substr(pos, lineEnd - pos));
        if (!util::isBlankLine(line) && line.starts_with('#')) {
            return lineEnd < to ? lineEnd + 1 : to;   // behind the heading's newline
        }
        if (eol == std::string_view::npos || eol >= to) {
            break;
        }
        pos = eol + 1;
    }
    return from;
}

/**
 * @brief Start of the `## Sources` heading within the text, `text.size()` when there is none.
 */
std::size_t sourcesHeadingStart(AStringView text, std::size_t from) {
    for (auto pos = from; pos < text.size();) {
        const auto eol = text.find('\n', pos);
        const auto line = util::stripCarriageReturn(text.substr(pos, std::min(eol, text.size()) - pos));
        if (Digests::isSourcesHeading(line)) {
            return pos;
        }
        if (eol == std::string_view::npos) {
            break;
        }
        pos = eol + 1;
    }
    return text.size();
}

/**
 * @brief Occurrences of `[[<title>` immediately followed by `]]` or `|` — the links that point at the page.
 * @details
 * After normalizeLinks every page link of a note starts with the page's exact title, so the delta of this count
 * before and after linkifyPageTitles is exactly what the linkify inserted for the page (normalizeLinks rewrites
 * links but changes neither their number nor their target). A longer title that begins with a shorter one
 * (`Лиса Хитрюга` against `Лиса`) does not match: the next byte is a space, not `]]` or `|`.
 */
std::size_t countLinksTo(AStringView text, AStringView title) {
    const auto bytes = text.bytes();
    const auto titleBytes = title.bytes();
    std::size_t count = 0;
    for (auto pos = bytes.find("[["); pos != std::string_view::npos; pos = bytes.find("[[", pos + 2)) {
        const auto target = pos + 2;
        if (target + titleBytes.size() > bytes.size() || bytes.substr(target, titleBytes.size()) != titleBytes) {
            continue;
        }
        const auto follow = target + titleBytes.size();
        if (bytes[follow] == ']' || bytes[follow] == '|') {
            ++count;
        }
    }
    return count;
}

/**
 * @brief Words of the text as runs of letters and digits (any alphabet), skipping what stands inside an existing
 *       `[[…]]`: a linked word is already a link, exact matching misses nothing there.
 * @details
 * The callback receives views into the text; it must not keep them past the call.
 */
template<typename F>
void forEachWord(AStringView text, F&& f) {
    constexpr auto isWordByte = [](char c) {
        const auto uc = static_cast<unsigned char>(c);
        return uc >= 0x80 || (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9');
    };
    const auto bytes = text.bytes();
    std::size_t start = std::string_view::npos;
    bool inLink = false;
    auto flush = [&](std::size_t end) {
        if (start != std::string_view::npos) {
            f(bytes.substr(start, end - start));
            start = std::string_view::npos;
        }
    };
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (!inLink && i + 2 <= bytes.size() && bytes.substr(i, 2) == "[[") {
            flush(i);
            inLink = true;
            ++i;   // consumed together with the next byte by the loop's own increment
            continue;
        }
        if (inLink && i + 2 <= bytes.size() && bytes.substr(i, 2) == "]]") {
            inLink = false;
            ++i;
            continue;
        }
        if (inLink) {
            continue;
        }
        if (isWordByte(bytes[i])) {
            if (start == std::string_view::npos) {
                start = i;
            }
        } else {
            flush(i);
        }
    }
    flush(bytes.size());
}

/**
 * @brief Codepoint start offsets of a UTF-8 string, as byte positions.
 */
AVector<std::size_t> codepointStarts(AStringView s) {
    AVector<std::size_t> starts;
    const auto bytes = s.bytes();
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if ((static_cast<unsigned char>(bytes[i]) & 0xC0) != 0x80) {
            starts << i;
        }
    }
    return starts;
}

/**
 * @brief One name of a page (the title or an alias) and the stems its declension forms are matched by.
 */
struct NameStems {
    AString name;

    /**
     * @brief The name minus its last one or two codepoints, a stem kept at least 3 codepoints long.
     */
    AVector<AString> stems;
};

NameStems nameStems(AStringView name) {
    NameStems result { .name = AString(name) };
    const auto bytes = name.bytes();
    const auto starts = codepointStarts(bytes);
    for (std::size_t cut = 1; cut <= 2; ++cut) {
        if (starts.size() < MIN_STEM_CODEPOINTS + cut) {
            continue;
        }
        result.stems << AString(bytes.substr(0, starts[starts.size() - cut]));
    }
    return result;
}

/**
 * @brief The per-page accumulators of a run.
 */
struct PageCounter {
    PageStat stat;
    AVector<NameStems> names;

    /**
     * @brief Declension form -> occurrences over all notes of the run.
     */
    AMap<AString, std::size_t> forms;
};

/**
 * @brief The declension measurement over one note body: which words would a stem match (the candidate minus its
 *       last one or two letters) find, that the exact matching does not.
 */
void countDeclensions(AVector<PageCounter>& counters, AStringView body) {
    forEachWord(body, [&](std::string_view word) {
        for (auto& counter : counters) {
            bool counted = false;
            for (const auto& name : counter.names) {
                if (word == AStringView(name.name).bytes()) {
                    continue;   // the name itself: exact matching finds it
                }
                if (counted) {
                    continue;   // one occurrence per page, whatever names of the page matched
                }
                for (const auto& stem : name.stems) {
                    if (word.starts_with(stem.bytes())) {
                        counted = true;
                        ++counter.forms[AString(word)];
                        break;
                    }
                }
            }
            if (counted) {
                ++counter.stat.declensions;
            }
        }
    });
}

/**
 * @brief Attributes the links the linkify inserted to their pages (see countLinksTo) and returns the total.
 */
std::size_t countLinksAdded(AVector<PageCounter>& counters, AStringView normalized, AStringView linked) {
    std::size_t total = 0;
    for (auto& counter : counters) {
        const auto added = countLinksTo(linked, counter.stat.title) - countLinksTo(normalized, counter.stat.title);
        counter.stat.links += added;
        total += added;
    }
    return total;
}

/**
 * @brief The `.md` notes of a folder, in a deterministic order (the filesystem order is not).
 */
AVector<APath> mdFiles(const APath& dir) {
    AVector<APath> result;
    if (!dir.isDirectoryExists()) {
        return result;
    }
    for (const auto& path : dir.listDir()) {
        if (path.isRegularFileExists() && path.extension() == "md") {
            result << path;
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

/**
 * @brief The result of one note: the rewritten text, or nullopt when nothing changed, and how many links the
 *       linking added (counted for a dry run too — the report is what `--apply` would write).
 */
struct ProcessedNote {
    AOptional<AString> rewritten;
    std::size_t linksAdded = 0;
};

/**
 * @brief The processed note.
 * @details
 * `prose` is the part the save-time linking applies to (the whole body of an entry, the text part of a digest);
 * `header` and `tail` bracket it unchanged, byte for byte. The same two functions the save path applies, in the
 * same order: the links the note already carries are normalized first, then every bare occurrence of an existing
 * page's title is linked. The per-scope accounting of the links is left to the caller (it knows the scope).
 */
ProcessedNote processNote(const AVector<Pages::Page>& pageList, AVector<PageCounter>& counters, bool apply,
                          bool linkAliases, AStringView prose, AStringView header, AStringView tail) {
    const auto normalized = page_tools::normalizeLinks(pageList, prose);
    const auto linked = page_tools::linkifyPageTitles(normalized, pageList, linkAliases);
    countDeclensions(counters, prose);
    if (linked == AString(prose)) {
        return {};
    }
    ProcessedNote result { .linksAdded = countLinksAdded(counters, normalized, linked) };
    if (!apply) {
        result.rewritten = AString(prose);   // changed, but a dry run writes nothing
        return result;
    }
    AString out;
    out += AString(header);
    out += linked;
    out += AString(tail);
    result.rewritten = std::move(out);
    return result;
}

}   // namespace

Report run(const Options& options) {
    const auto startedAt = std::chrono::steady_clock::now();
    // the run journals through the session it was given; a bare run() call still leaves its trace
    const maintenance_log::Session fallbackSession { .trigger = "diary-linkify" };
    const auto& session = options.session ? *options.session : fallbackSession;
    const Pages pages({ .diaryDir = options.diaryDir });
    const auto pageList = pages.list();

    Report report;
    // the standing choice is the config knob; `--with-aliases` measures the alias mode for one run
    const bool linkAliases = options.linkAliases || config().linkifyPageAliases;
    report.linkAliases = linkAliases;
    AVector<PageCounter> counters;
    counters.reserve(pageList.size());
    for (const auto& page : pageList) {
        PageCounter counter;
        counter.stat.title = page.title;
        counter.stat.aliases = page.aliases;
        // the names of the page: the title and the aliases, deduplicated up to case and spacing (an alias spelled
        // as the title adds no form to look for)
        ASet<AString> seen;
        const auto pushName = [&](AStringView name) {
            const auto folded = page_tools::foldName(name);
            if (folded.empty() || !seen.insert(folded).second) {
                return;
            }
            counter.names << nameStems(name);
        };
        pushName(page.title);
        for (const auto& alias : page.aliases) {
            pushName(alias);
        }
        counters << std::move(counter);
    }

    for (const auto& path : mdFiles(options.diaryDir)) {
        auto text = readNote(path);
        const auto headerEnd = bodyOffsetOf(text);
        ++report.scanned;
        const auto processed = processNote(pageList, counters, options.apply, linkAliases,
                                           AStringView(text).substr(headerEnd),
                                           AStringView(text).substr(0, headerEnd), {});
        if (processed.rewritten) {
            ++report.changed;
            report.links += processed.linksAdded;
            report.linksEntries += processed.linksAdded;
            if (options.apply) {
                AFileOutputStream(path) << *processed.rewritten;
            }
        }
    }

    if (options.digests) {
        for (const auto& path : mdFiles(options.diaryDir / "digests")) {
            auto text = readNote(path);
            const auto headerEnd = bodyOffsetOf(text);
            // the text part lives between the title heading and the `## Sources` section; both stay as they are
            const auto sourcesStart = sourcesHeadingStart(text, headerEnd);
            const auto titleEnd = titleHeadingEnd(text, headerEnd, sourcesStart);
            ++report.scannedDigests;
            const auto processed = processNote(pageList, counters, options.apply, linkAliases,
                                               AStringView(text).substr(titleEnd, sourcesStart - titleEnd),
                                               AStringView(text).substr(0, titleEnd),
                                               AStringView(text).substr(sourcesStart));
            if (processed.rewritten) {
                ++report.changedDigests;
                report.links += processed.linksAdded;
                report.linksDigests += processed.linksAdded;
                if (options.apply) {
                    AFileOutputStream(path) << *processed.rewritten;
                }
            }
        }
    }

    if (options.pages) {
        for (const auto& path : mdFiles(options.diaryDir / "pages")) {
            auto text = readNote(path);
            const auto headerEnd = bodyOffsetOf(text);
            // the `# <title>` line is the page's header on disk and stays as it is; the note below it is linked
            // exactly as the save path does, the page not linking itself
            const auto titleEnd = titleHeadingEnd(text, headerEnd, text.size());
            const auto self = Pages::parseFile(path.filenameWithoutExtension(), text);
            const auto prose = AStringView(text).substr(titleEnd);
            ++report.scannedPages;
            const auto normalized = page_tools::normalizeLinks(pageList, prose);
            const auto linked = page_tools::linkifyPageOwnNote(normalized, pageList, self, linkAliases);
            countDeclensions(counters, prose);
            if (linked != AString(prose)) {
                ++report.changedPages;
                const auto added = countLinksAdded(counters, normalized, linked);
                report.links += added;
                report.linksPages += added;
                if (options.apply) {
                    AString out;
                    out += AString(AStringView(text).substr(0, titleEnd));
                    out += linked;
                    AFileOutputStream(path) << out;
                }
            }
        }
    }

    for (auto& counter : counters) {
        AVector<std::pair<AString, std::size_t>> forms;
        for (const auto& [form, count] : counter.forms) {
            forms << std::pair { form, count };
        }
        std::sort(forms.begin(), forms.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) {
                return a.second > b.second;
            }
            return a.first < b.first;
        });
        if (forms.size() > TOP_FORMS) {
            forms.resize(TOP_FORMS);
        }
        counter.stat.topForms = std::move(forms);
        report.pageStats << std::move(counter.stat);
    }

    maintenance_log::log(session,
                         "linkify.done",
                         { .applied = options.apply,
                           .mode = report.linkAliases ? "titles+aliases" : "titles",
                           .scannedEntries = static_cast<int>(report.scanned),
                           .changedEntries = static_cast<int>(report.changed),
                           .linksEntries = static_cast<int>(report.linksEntries),
                           .scannedDigests = static_cast<int>(report.scannedDigests),
                           .changedDigests = static_cast<int>(report.changedDigests),
                           .linksDigests = static_cast<int>(report.linksDigests),
                           .scannedPages = static_cast<int>(report.scannedPages),
                           .changedPages = static_cast<int>(report.changedPages),
                           .linksPages = static_cast<int>(report.linksPages),
                           .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt)
                                        .count() });
    return report;
}

}   // namespace diary_linkify
