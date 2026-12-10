#pragma once

#include <AUI/Common/AOptional.h>
#include <AUI/Common/AString.h>
#include <AUI/Common/AStringVector.h>
#include <AUI/Common/AVector.h>
#include <AUI/IO/APath.h>

#include <cstdint>

/**
 * @brief Pages ("cards" of people, chats and topics): Kuni's working notes about a person, a chat or a topic, one
 * Markdown file per page in the `pages` subfolder of the diary vault (so the folder stays openable as an Obsidian
 * vault).
 * @details
 * A page is written by code from a `Page:` piece of the mandatory dump response (never by a tool) and replaced on
 * write: pages are her working notes, like working memory and sticky notes, not diary entries. A page is never
 * embedded as an entry and never goes through the plagiarism check.
 *
 * The page file is a plain Markdown note with a block-YAML frontmatter Kuni writes itself:
 *
 * ```
 * ---
 * id: 123456789
 * aliases:
 *   - Пётр Смирнов
 *   - FoxRunner
 * ---
 * # <title>
 * <her note; may contain [[Other page title]] links>
 * ```
 *
 * `id` is the numeric Telegram identity of the person or chat the page is about (identity is the numeric id; names,
 * nicknames and @usernames are aliases that change and can be spoofed). A page without an id is a topic page. There
 * are no fixed entity types: the same mechanism serves people, chats and topics. Any other properties in the
 * frontmatter (added by hand in Obsidian) are preserved verbatim on save.
 */
class Pages {
public:
    struct Init {
        /**
         * @brief Directory of the diary vault; the pages live in its `pages` subfolder.
         */
        APath diaryDir;
    };

    struct Page {
        /**
         * @brief Title of the page: the heading in the note, also the first line of the `Page:` piece.
         */
        AString title;

        /**
         * @brief Numeric Telegram identity of the person or chat the page is about; nullopt for a topic page.
         */
        AOptional<std::int64_t> id;

        /**
         * @brief Alternative names (@usernames, nicknames, spellings) of the page's subject.
         */
        AStringVector aliases;

        /**
         * @brief The note itself, verbatim; may contain `[[Other page title]]` links.
         */
        AString note;

        /**
         * @brief Raw frontmatter lines Kuni does not interpret (added by hand in Obsidian). Written back unchanged.
         */
        AStringVector extraFrontmatter;

        /**
         * @brief File stem the page is stored under; empty for a freshly parsed piece (derived from the title on
         * save).
         */
        AString fileName;
    };

    explicit Pages(Init init) : mDiaryDir(std::move(init.diaryDir)) {}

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
     * @brief Finds a page by its numeric Telegram identity.
     */
    [[nodiscard]] AOptional<Page> byId(std::int64_t id) const;

    /**
     * @brief Writes the page to the vault, replacing an existing page with the same title or the same id.
     */
    void save(const Page& page) const;

    /**
     * @brief True when a piece of the dump response claims to be a page: its first line starts with `Page:`.
     */
    [[nodiscard]] static bool isPagePiece(AStringView piece);

    /**
     * @brief Parses a `Page:` piece of the dump response into a page.
     * @details
     * The header lines are parsed by code, not by the prompt: `Page:` (required, the very first line; an empty title
     * rejects the whole piece), optional `ID:` (digits only; anything else is dropped with a warning) and optional
     * `Aliases:` (comma-separated). The rest of the piece is the note and is stored verbatim.
     *
     * @return nullopt when the piece is not a valid page (it must not be stored as an entry either).
     */
    [[nodiscard]] static AOptional<Page> fromPiece(AStringView piece);

    /**
     * @brief Serializes the page to its on-disk representation: block-YAML frontmatter, `# <title>` heading, note.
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
};
