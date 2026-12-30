#pragma once

#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Common/AVector.h>
#include <AUI/IO/APath.h>

#include <cstdint>
#include <functional>

/**
 * @brief Pages ("cards"): Kuni's working notes, one Markdown file per page in the `pages` subfolder of the diary
 * vault (so the folder stays openable as an Obsidian vault).
 * @details
 * A page is written by code from a `Page:` piece of the mandatory dump response (never by a tool) and replaced on
 * write: pages are her working notes, like working memory and sticky notes, not diary entries. A page is never
 * embedded as an entry and never goes through the plagiarism check.
 *
 * The page file is a plain Markdown note with a block-YAML frontmatter — the page's properties, exactly what
 * Obsidian shows as properties:
 *
 * ```
 * ---
 * id: 123456789
 * aliases:
 *   - Пётр Смирнов
 *   - FoxRunner
 * mood: рыжее
 * ---
 * # <title>
 * <her note; may contain [[Other page title]] links>
 * ```
 *
 * `id` is a numeric key Kuni gives a page: the identity of whatever the page is about outside the diary. The diary
 * stores, matches and prints it; what it denotes is not the diary's business. Names, nicknames and @usernames are
 * aliases that change and can be reused. A page without a key is a page about a topic. There are no fixed entity
 * types: the same mechanism serves them all.
 *
 * The frontmatter is the page's set of properties; Kuni may give a page any keys she finds useful, and the
 * properties she does not mention on a rewrite keep their values (a piece replaces a page, but not the properties
 * she left out). The diary itself interprets only what its own mechanisms need: `aliases` (links resolve through
 * them) and the key `id` (a page is matched, replaced and attached by it). Everything else is stored as written.
 */
class Pages {
public:
    struct Page;
    static constexpr std::size_t MAX_BODY_CODEPOINTS = 5'000;

    [[nodiscard]] static std::size_t bodySize(AStringView body);
    /** Removes embedded dump envelopes, leaving the following Markdown intact. */
    [[nodiscard]] static AString stripWriteHeaders(AStringView text, bool keepFirst = false);

    struct Init {
        /**
         * @brief Directory of the diary vault; the pages live in its `pages` subfolder.
         */
        APath diaryDir;

        /**
         * @brief Called after a page was written to the vault.
         * @details
         * The Diary owns the only Pages and hooks the link index reset here: the pages' notes are part of the
         * all-notes link index (Diary::noteLinkCounts), so a page write changes the links of the vault, and the
         * index built before the write answers for the pages as they were then.
         */
        std::function<void()> onSaved;
        std::function<AString(const Page&)> noteForModel;
    };

    /**
     * @brief One frontmatter property of a page: the key as written and the value as written (a flow list stays
     *       `"[a, b]"`); an empty value removes the property when the page replaces an existing one.
     */
    struct Property {
        AString key;
        AString value;
    };

    struct Page {
        /**
         * @brief Title of the page: the heading in the note, also the first line of the `Page:` piece.
         */
        AString title;

        /**
         * @brief Alternative names (nicknames, other spellings) of the page's subject. The diary interprets them:
         *       the links the model writes resolve through them.
         */
        AStringVector aliases;

        /**
         * @brief The page's frontmatter properties, in order, as written — `id` and everything else Kuni or a hand
         *       in Obsidian put there. The diary interprets none of them here; it stores and writes them back.
         */
        AVector<Property> properties;

        /**
         * @brief The note itself, verbatim; may contain `[[Other page title]]` links.
         */
        AString note;

        /**
         * @brief File stem the page is stored under; empty for a freshly parsed piece (derived from the title on
         * save).
         */
        AString fileName;

        /** Revision of the complete file that was read from the vault. */
        AString revision;

        /**
         * @brief The page's numeric key: the `id` property read as a number.
         * @details
         * A typed view on the properties, for the code that matches, replaces and attaches pages by the key —
         * the properties are the thing itself, and this reads the one the diary's mechanisms need. Absent or
         * malformed means the page carries no key.
         */
        [[nodiscard]] AOptional<std::int64_t> id() const;

        /**
         * @brief The value of a property by its key (case-insensitive); nullopt when the page does not carry it.
         */
        [[nodiscard]] AOptional<AString> property(AStringView key) const;
    };

    explicit Pages(Init init)
      : mDiaryDir(std::move(init.diaryDir)), mOnSaved(std::move(init.onSaved)), mNoteForModel(std::move(init.noteForModel)) {}

    /** The rendered note for recall. Ownership and the file on disk use the original body. */
    [[nodiscard]] AString noteForModel(const Page& page) const {
        return mNoteForModel ? mNoteForModel(page) : page.note;
    }

    /**
     * @brief Directory the page files are stored in.
     */
    [[nodiscard]] APath directory() const { return mDiaryDir / "pages"; }

    /**
     * @brief All pages, sorted by title. Reads the pages folder from disk on every call: pages are few, and the
     * folder may be edited by hand in Obsidian.
     */
    [[nodiscard]] AVector<Page> list() const;

    /**
     * @brief Finds a page by its numeric key — numbers are matched, and what they denote is not the diary's
     *        business.
     */
    [[nodiscard]] AOptional<Page> byId(std::int64_t id) const;

    /**
     * @brief Writes the page to the vault, replacing an existing page with the same title or the same key.
     * @details
     * When the page replaces an existing one, its properties are merged with the old page's: a property the new
     * page does not mention keeps its old value, a property the new page mentions replaces its old value, and a
     * property mentioned with an empty value is removed.
     */
    void save(const Page& page) const;

    /** Creates a draft at its canonical filename without overwriting an existing file. */
    void create(const Page& page) const;

    enum class WriteBodyResult { WRITTEN, UNCHANGED, STALE, TOO_LARGE };

    /** Changes only the body of the file whose revision was validated. */
    [[nodiscard]] WriteBodyResult writeBody(const Page& current, AStringView body, bool append) const;

    /**
     * @brief True when a piece of the dump response claims to be a page: its first line starts with `Page:`.
     */
    [[nodiscard]] static bool isPagePiece(AStringView piece);

    /**
     * @brief Parses a `Page:` piece of the dump response into a page.
     * @details
     * The header lines are parsed by code, not by the prompt. `Page:` is required on the very first line (an empty
     * title rejects the whole piece). Then any number of property lines follow — `key: value`, the key an ASCII
     * word (`[A-Za-z_][A-Za-z0-9_-]*`, matched case-insensitively), the value as written; a value with commas
     * becomes a list on disk. `id` and `aliases` are ordinary keys: the first is the page's numeric key, the second
     * feeds the interpreted alias list. The property block ends at the first line that is not such a line — the
     * rest of the piece is the note and is stored verbatim, so a note line that merely looks like `key: value`
     * stays in the note as long as some line before it broke the block.
     *
     * @return nullopt when the piece is not a valid page (it must not be stored as an entry either).
     */
    [[nodiscard]] static AOptional<Page> fromPiece(AStringView piece);

    /**
     * @brief Serializes the page to its on-disk representation: block-YAML frontmatter, `# <title>` heading, note.
     * @details
     * The properties are written in their stored order (`id` where it sits), `aliases` follow as a block list. A
     * value with commas is written as a flow list, so Obsidian shows it as a list property; a hand-edited flow
     * value round-trips byte for byte, and a hand-edited block list survives as the same list of items, rewritten
     * in the flow form — the same properties to Obsidian.
     */
    [[nodiscard]] static AString serialize(const Page& page);

    /**
     * @brief Parses a page file read from the vault. Tolerant: a hand-written or Obsidian-rewritten file is still a
     * page (the file stem becomes the title when the note has no heading).
     * @details
     * Public for `kuni diary-linkify`, which parses every page note it rewrites in place; {@link list()} uses it
     * too.
     */
    [[nodiscard]] static Page parseFile(AString fileStem, AStringView text);

private:
    APath mDiaryDir;
    std::function<void()> mOnSaved;
    std::function<AString(const Page&)> mNoteForModel;
};
