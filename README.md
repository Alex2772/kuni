# kuni (くに)

LLM character AI (serverside harness). It interacts with the world through a text-based Telegram Client optimized for
LLM (tdlib; not to be confused with Telegram Bot API). It features RAG (persistent memory storage with ANN search)
and nightly sanity checks.

## Goals

- Prove C++20 can be used for AI and backend development.
- Prove AI psychosis is a thing.
- Make an AI character that can remember people, events, read news and create emotional bond with people.
- Make interaction interface between AI <-> Telegram as close to human as possible. I.e., LLM sees list of their chats,
  unread messages, replies, forwards, photos, stickers, etc.
- Bot's online state, open/close chat API calls and read marks (in TG it is two checkmarks) are carefully handled to
  make it feel like you are talking to a real human.

## Community

Feel free to chat and ask questions:  

- **Discord**: [![discord badge](https://dcbadge.limes.pink/api/server/https://discord.gg/jq2WySpg6m?style=flat)](https://discord.gg/jq2WySpg6m)
- **Telegram**: https://t.me/kuni_loverz

## Technical details

- C++20 CMake-based project with heavy usage of modern C++ features such as coroutines
- Uses [tdlib](https://core.telegram.org/tdlib) for Telegram API access

The worker publishes the same tool schema on every conversation request so the provider can reuse its prompt
prefix. Opening a chat changes which operations are available. The tool dispatcher checks that state before it
runs a handler.

# Human behavior replication

## Emotions/fellings

**Def. by Wikipedia** Emotions are physical and mental states brought on by neurophysiological changes, variously
associated with thoughts, feelings, behavioral responses, and a degree of pleasure or displeasure. There is no
scientific consensus on a definition.

**Solution for Kuni** while LLM's neuron weights can't be affected by external events, it successfully predicts
subsequent emotional reaction in textural format (like in artistic literature). LLM is asked to respond emotionally and
preserve these effects in diary. (e.g. "person shared their salary was increased, so I felt proud for them and my mood
was good")

## Learning

**Def.** Learning is adjusting neuron weights.

**Solution for Kuni** LLM learning is expensive. Instead, we use a RAG to alter LLMs behavior by inserting relevant
diary entries.

The recall itself lives in code, not in a prompt: on every incoming message the diary may be queried by the embedding
of the conversation tail and the most related entries ride along as compact cards prepended to the last message, one
turn each (`misc.diary_injection_*`). What the default configuration does after a fresh start: the page triggers are
on — `misc.diary_injection_names` injects a page whose title or alias the incoming message names as whole words,
case-insensitively (at most two pages, before the entry cards, the excerpt bounded by `misc.diary_injection_name_chars`;
in the A/B its page cards clearly helped 11% of the time and scored 49 : 50 against no injection, and with the new
epilogue line her use of the page's knowledge went from 3 of 17 to 7 of 12 in the replay) — and
`misc.diary_injection_short_aliases` extends the same page cards to names of 3–4 codepoints — short nicknames like
«Лис» the 5-codepoint floor ignores — but fires only when the aliased page ranks inside the top-k
(`misc.diary_injection_short_alias_top_k`, 10) of the message-vs-page cosine ranking (precision 1.00 at k = 10 on 300
real turns, recall 36% of the genuine nickname mentions), which needs a vector for every page (kept in the embedding
sidecar, invalidated when the page's visible text changes). Missing and stale page vectors warm up in the background at startup
when the short-alias trigger is enabled; `kuni diary-embed --pages` fills them before the instance starts. While
vectors are warming, a turn skips the confirmation instead of waiting. `misc.diary_injection_semantic_pages` (on by
default) also requires the rank confirmation for single-word names of any length. Telegram page recall uses the latest
sender's unread messages, excluding generated visual descriptions. Semantic recall injects a page with a strong topical cosine match (at least 0.55; 11 of 12 judged picks in a 300-turn
replay were relevant). For weaker matches it ranks the pages named in working memory against what the conversation
partner actually said, also considering an embedding instruction about the character's own life. Topical current-page
matches must be among the first 40 pages by raw similarity and agree with the instructed query. For broad questions
about current life, cached semantic reference embeddings distinguish questions about the character from those about other people before admitting a weaker
page match. Open-ended questions can therefore surface a current page even when no title occurs in the message.
Topical recall runs when no named page was added, with the same cooldown. Weak topical matches also need lexical
evidence from the note beyond its name. For weaker topical queries, recent entries that independently link to the
same relevant page confirm the topic; a compact card can
include recent dated evidence from those linked notes. Unchanged chat-open pages are kept once in the shared context,
and their new relevant evidence is selected independently of the page's deduplication. Among pages that pass the semantic relevance
threshold, a recent linked entry adds a freshness bonus of up to 0.05, fading over 14 days. Numeric page keys
use the entry’s validated ids for that association. With semantic page recall enabled and the general entry probe disabled,
an explicit question whose subject is missing from the recalled cards can still recall one entry directly. A subject word must occur
in a small fraction of the entries, the entry must pass `misc.diary_injection_min_relatedness` by embedding similarity, and
the card contains the passage matching that question. This search includes legacy entries without a numeric page association.
The general entry probe and the reasoning probe are off by default: `misc.diary_injection_max_entries`
cards — measured on replayed production turns, no injected trigger beat no injection and only about 3% of the entry
cards helped the reply — and `misc.diary_injection_reasoning`, whose cards clearly helped 24% of the time but against
no injection lost 58 : 40. A name standing in a tag attribute (a sender name), inside a `<system_reminder>` or inside
a `<page>` block the chat-open injection puts into the message never triggers, and a page the chat-open injection
already put into the message as a block is not carded again. The reasoning probe
(`misc.diary_injection_reasoning`) embeds the previous turn's own reasoning when turned on (the first assistant message
with a reasoning between the previous user message and the incoming one) and adds at most one entry card before the
message-probe cards; the reasoning never mixes into the message probe's query.
`misc.diary_injection_max_age_days` (0, the default, meaning no limit) caps how old an injected entry card may be —
the message probe's, the reasoning probe's and the explicit-question evidence; the page cards are unaffected.

`misc.diary_injection_streaming_reasoning` searches over the current response as the model reasons. The diary model
selects at most one page per call, citing an excerpt and a matching span of reasoning. The kernel checks both citations
before the page can trigger a replay. To continue from the draft instead, set
`misc.diary_injection_reasoning_continuation_rounds` to the maximum number of extra requests per notification. Each
round puts the draft's `reasoning_content` and a technical user message carrying a `<system_reminder>` with a new
card at the end of the request. The reminder describes a spontaneous, private recollection from the character's
own diary. The worker
stops on the configured limit, no verified page, or a failed replay. It retains the last valid answer. The added
messages live in the model's requests for the current notification. The worker log records the card after
`Reasoning recall injected page=` and the number of completed rounds after `Reasoning recall continuation rounds=`.
The default value of 0 uses one replay with the card prepended to the notification.

Kuni requires some RLHF to adopt for its human collaborators. Just chat with it, and it will learn what is acceptable
and what is not.

### Diary entry format

The diary (`data/diary/`) is a directory of Markdown notes, meant to be opened as an Obsidian vault and readable by
hand. Each entry is a note named `YYYY-MM-DD HH-MM-SS <title>.md` (the timestamp is the entry id in UTC) with a
block-YAML frontmatter:

```yaml
---
id: 1792838400
score: 4.03
lastUsed: "2026-11-02 10:11:12"
usageCount: 5
---
<entry text>
```

Properties that Kuni does not understand (the user's `tags`, `aliases`, ...) are preserved verbatim when Kuni rewrites
the entry. Embedding vectors are not stored in the notes: they live in a rebuildable sidecar cache
(`data/diary/.kuni/embeddings/<id>.bin`), so a note stays human-sized. An entry without a sidecar record simply has no
embedding until one is generated on demand during a query. Every record knows the text its vector was computed from (a
64-bit fingerprint of the note's visible text — the `[[wikilink]]` markup stripped, so adding links never invalidates a
stored vector): the owner fixing notes by hand in Obsidian is picked up on the next query, which re-embeds exactly the
notes whose text changed and sends no request for a vault of unchanged notes. Records written before the fingerprints
existed carry none; such a record is trusted only until its note changes (the note's modification time against the
record's own time — an edit made later is always caught), and `kuni diary-migrate` adopts the unchanged ones without a
single embedding request by stamping the fingerprint of each note's current text into its record (the vector is kept).

Old-style notes (`<unix-seconds>.md` with a one-line JSON header carrying the embedding) are still readable and get the
new header on their next save, keeping their old file name. `kuni diary-migrate [--titles <json> | --titles-file
<path>] [--dry-run]` converts the whole directory at once: new headers, embeddings moved into the sidecar, readable
names (titles from `--titles` — a flat `{"<id>": "<title>"}` object, or the same object as a file, for a diary too
large for one command-line argument — else from the first line of the body). Idempotent and safe to re-run.

The sidecar store is a cache, and `kuni diary-embed [--dry-run] [--entries|--digests|--pages|--all]` is how it is rebuilt: it
embeds every entry, digest and page that has no current record (missing, unreadable, or computed over an older text of the
note), by default all three kinds, at most 4 requests in flight (one for pages), with a scanned/current/embedded/failed summary. `--dry-run`
scans and reports, sends nothing. Failed requests are counted, not retried — a second run picks them up. This is the
way out of a mass invalidation (an old-format store whose notes changed since, a switch of the embedding model): one
bulk run instead of the first query paying for tens of thousands of lazy embeddings. With a large generative model
resident on the same Ollama host, four requests in flight make the server swap the embedding model in and out for each
of them — measured 0.7 records/s against about 3/s with `--in-flight 1` (and about 66/s when the embedding model is
alone on the host) — so pass `--in-flight 1` there.

### Pages and digests

Two more kinds of notes live in the same vault, both written outside the diary entries:

- **Pages** (`data/diary/pages/<title>.md`) are Kuni's working notes about whatever deserves a page of its own: who
  they are, how she knows them, what is going on. A page is an Obsidian note, and its frontmatter is a set of
  properties Kuni writes herself — right in the `Page:` piece of the dump, as `key: value` lines after the title;
  `id` and `aliases` are ordinary keys among them. `id` is a numeric key Kuni gives a page: the identity of
  whatever the page is about outside the diary. The diary stores, matches and prints it; what it denotes is not
  the diary's business — names change, the key does not, and matching, replacing and attaching pages by it is her
  security. She copies it from the context, never invents it, and may add any other property she finds useful;
  properties a rewrite does not mention keep their old values, a mentioned property replaces its old value, an
  empty value removes it, and what a hand added in Obsidian survives a rewrite (a flow value byte for byte, a
  block list as the same items in the flow form — the way Obsidian itself collapses lists). A diary piece may
  name the pages it belongs to with a `Users:` line of the same keys. When a chat opens, its page is shown to
  the model.
- **Digests** (`data/diary/digests/digest-L<level>-<n> <title>.md`) are the digest pyramid: a level-1 digest
  summarises a handful of entries, a higher level summarises digests, up to a table of contents of the whole memory.
  A digest note has no frontmatter; its text may wrap entities in `[[wikilinks]]`, and every link of the note that
  names an entry or another digest is a source (the `## Sources` heading the builder writes is a convention for the
  human reader, not a requirement; a dangling link shaped like a note name is a missing source, the rest are entity
  links). The title carries no link markup (a `# [[Куни]] …` heading is the title `Куни …`), the source names
  resolve the way Obsidian resolves links — case-insensitively, with loose whitespace — and a digest is embedded
  without the markup. The pyramid is built by the binary itself: `kuni pyramid-build` clusters the entries
  (deterministically, groups of about six) and writes one digest per cluster, level by level, through the diary LLM
  endpoint — unambiguous page titles in a digest are linked in code, so the links never depend on
  the model alone. It is still a cache, rebuildable from the entries: a full run (`kuni pyramid-build`) keeps the
  digests already in the output folder and builds what is missing, and a running instance is maintained
  incrementally — every night the sleep builds only what the existing digests do not cover yet (see
  **Sleeping**); the application otherwise only reads it. The command is made for unattended runs: `--llm <base url>` and
  `--model <model>` override the chat endpoint of this run only (the config is never written, the configured
  bearer key stays), and `--abort-after <n>` stops launching new digests once `n` completed digests in a row came
  back with no answer at all (rejected answers prove the endpoint alive and never count) — so an endpoint that
  went away does not burn the whole budget; the default is 3, `0` disables the abort. An incremental run
  additionally gives up on indigestible clusters after three failed nights (`--retry-given-up` retries them
  once, see **Sleeping**).

Pages grow while Kuni sleeps. With the organizer disabled, the overview keeps verbatim excerpts from levels 4, 3 and 2, each linked to its
digest. When the upper layers have no usable excerpt, an L1 digest or an original entry supplies a cited
prose introduction. The refresh also searches raw entries and all digest levels for excerpts that name the page by a
canonical wikilink, an unambiguous title or a unique alias. The diary model selects up to four numbered passages.
The kernel verifies that the passages still exist in their source files and writes them with citations under
`## Details`. The overview and details share a codepoint budget. `## See also` and the source counts follow.
The model-facing view places details first so short excerpts retain the concrete facts.
The model sees a bounded request per page and the refresh makes at most eight requests per run.
For a question that clearly names a page, recall also looks for the detail in the original entries linked
through that page's digests. It matches the question's topical terms against attributable passages.
One relevant excerpt can accompany the page preview even when the preview already mentions the topic.
The branch uses the existing memory budget and makes no additional model call.

`kuni pages-organize` runs a tool-enabled diary session through `general.llm_diary` and previews its proposals.
`--apply` publishes accepted citations to harness-owned pages. Repeat `--title` and `--entry` to replay a specific
set of pages and source notes. The agent uses `list_new`, `diary_read` and `diary_grep` to gather evidence.
`propose_updates` appends a verified quotation. `write_overview` submits complete prose with the assigned revision
and original note IDs. The kernel checks the read sources, page links and body budget before publication.

Shared names are left unlinked until the context distinguishes the subjects. The dump, digest builder
and page editor receive a bounded list of matching files and opening descriptions. A canonical link
can use a shared label, for example `[[Mercury (planet)|Mercury]]` alongside `[[Mercury (element)|Mercury]]`.
Opening a conversation by numeric key does not also inject an unrelated namesake through a shared alias.

A page can attach a clarification to an older entry using a two-line Obsidian callout.
For example, replace the links below with the original file stems.

```markdown
> [!update] [[Earlier observation]]
> The observatory revised the date after checking its logbook. [[Later observation]]
```

The editor must read and cite both originals. The later entry must have a newer timestamp.
The clarification is an editorial interpretation. Search can show it alongside historical evidence.
Existing verified updates retain their own attribution. The original notes stay unchanged.

With `misc.diary_page_organizer` enabled, sleep and `pages-pass` also draft new articles this way.
Creation requires two distinct read originals naming the subject. Unfinished groups remain in the lifecycle
state for a later pass. A ten-minute scheduling window limits new drafting sessions per pass.
The hot-reloaded `diary_overview.md` supplements `diary_organizer.md`.
Search and reading use the same tools as the main conversation. Organizer reads leave source files and their
usage counters intact. The citation pass is scoped to two pages and 20 recent entries, with 150 seconds for model calls.
The maintenance journal records `organizer.tool`, `organizer.proposal`, and `organizer.done`. Enabling
`misc.diary_page_organizer` selects the organizer for the page stage of sleep. A pass with no eligible pages
ends without a model call. The wake-up result and `session.end` record the editor's stop reason separately.

Page writes have a 5,000-character body limit. A dump that would exceed it stays in the page draft queue.
The night organizer prioritizes one large page, reads its block catalog with `diary_read` and `next_blocks`,
and assigns the blocks to thematic pages with `move_blocks` and `finish_structure`. Each child has a backlink,
and the original keeps its opening prose followed by short links. For a page without opening prose, the editor
provides a factual introduction in `finish_structure`. Links are grouped
under the relevant year, period, or topic. Several phases can share one topic index. A single new detail links directly from the parent. The kernel checks the
original revision and every output size before publishing the details and finally updating the overview.
The structural pass has 280 seconds for model calls. It stops repeated tool batches against the same plan
and repeated output exhaustion without progress. The nightly queue records the last attempt per page revision
in `.kuni/structure_attempts.json`. A new revision can enter immediately, failed revisions go to the back of
the queue, and a successfully published revision leaves it. Plans live in memory during the pass.
`pages-organize --title <title> --focus <text>` can replay a specific structure problem on a vault copy.

Every night the entity pass reads the entries it has not seen yet (one diary-endpoint request per entry) and the
model lists the named entities worth a page; code compares them with the existing pages by folded spelling —
case- and whitespace-folded, never merged by similarity or containment («Пётр Смирнов» and «Пётр» stay two names):
a miss costs a missing page, a false merge would put one person's facts on another's page. A name that three or
more entries mention and that has no page gets one when its sources can supply a factual body.
The harness owns the bodies it writes. State records their fingerprints, the digest set and the current evidence
input. On sleep, refresh follows the pyramid step and reconsiders owned pages when those inputs change. The file
name and frontmatter stay. If the file changed during the request or the answer fails validation, the current page
stays available. The pending body fingerprint lets a later run recover an interrupted publication. Hand-made
pages and pages with a different body fingerprint remain under their author's control. The journal records
completed and deferred work. `kuni pages-rebuild` is a dry run by default. Use `--apply` to write, `--all` for
owned pages, or one or more `--title <t>` arguments. Use `--evidence` to select details with the diary model.
`--force` permits replacing the bodies of explicitly named hand-made or hand-edited pages.

Names with one or two entries are not pages, and a page with ten or more linked entries newer than its file has
grown: both are listed in the tail of the next dump (`prompts/page_lists_append.md`). Existing pages use
`Mode: append` for new material. A destructive `Mode: full-overwrite` requires a full read of the current
revision and an unchanged harness-owned page. Both edits preserve frontmatter. Page drafts wait in
`data/diary/.kuni/page_drafts/` until the kernel confirms the write. A rejected draft stays outside diary search.
The model gets one round of feedback before the dump ends. To repair an append with the wrong ID, it must approve
the exact ID from a full read of the target's current page. The kernel retries transient write failures on the
next dump. A name belongs to one page: a
new page with an alias that folds onto
another page's title, or onto an alias another page already carries, loses that alias — the first page to claim a
name keeps it — and the dropped names are journaled (`dropped_aliases` on `page.written`). The whole of it is
journaled (`pages.pass`, `pages.list_enqueued` / `list_delivered` / `list_acted`, `page.written`, `page.rebuilt`,
`page.rebuild`) and held in one rebuildable cache, `data/diary/.kuni/pages_state.json`. The commands:
`kuni pages-bootstrap` rebuilds the state from the diary without any model call (`--discover` additionally runs the
extraction over all entries and creates the missing pages), `kuni pages-pass` runs one nightly pass by hand, and
`kuni pages-rebuild` runs one refresh by hand.

Prompts are data: a runtime keeps whatever text it already has. `prompts/page_draft.md` and
`prompts/page_about_check.md` are obsolete — the draft path is gone, and nothing reads these files any more; they
may be deleted from a runtime. The `diary_save` seed gained one rule (a page she writes in a dump ends with
`## See also` citing what it was drawn from): a runtime where `prompts/diary_save.md` already exists keeps its old
text — replace that file by hand with the seed from `src/prompts.cpp` (`DIARY_SAVE_SEED`) if the rule is wanted;
the hot reload picks it up.

The diary is a standalone thing: notes, links, pages. Its code does not know that Telegram exists — no message
formats, no chat records, no conversations, nothing decided by the sign of a number. Ids are data: Kuni writes
them into the dump pieces (`ID:`, `Users:`, page properties), the diary stores, matches and prints them like any
property, and what they denote is not the diary's business. The knowledge of what an id means — which chat is
which page, where the numbers in a dumped context come from — lives in the application (`llmui/`, `AppBase`,
`App`): it collects the ids of a dumped context and hands them to the save path as a plain set of numbers, and
when a chat opens it only resolves the page references (the chat's id, the senders', the title) — the pages are
loaded and composed into the message by the notification cycle itself (`page_injection::injectPages`), whatever
the channel is. Kuni herself is the application's part that knows both.

The model reaches all of it through tools that hand over the raw notes — `diary_search`, `diary_grep`, `diary_find_pages`, `diary_overview`, and `diary_read`.
`diary_read` takes one `note` (an ID, name, alias or `[[wikilink]]`), and resolves the note among entries, pages and
digests. If names collide, it lists the matching relative paths. `diary_grep` is the one
exact-text search over every kind of note — entries, digests and pages alike: a single `pattern`, a list of `any_of`
terms (any of them matches) or a list of `all_of` terms (every one required). A hit is a link and the passage that
answers the query: the heading `## [[name]]` is exactly the name the read tool takes, so the model opens the link it
sees, and the passage is the note's line that holds the most of the query's words — cut, in a long line, to a window
around the rarest of them, with every occurrence of a query word in bold (`**так**`, a word inside `[[…]]` bolds the
link, a word that is an alias bolds the alias) — so the snippet is the reason the note matched, as in a search
engine; the footer explains by the name's shape which tool opens it. Relevance has more weight than the number of
links: the hits are ranked by how strongly the query's words occur (saturated, the note's length taken into
account), lines that carry all the words counting extra — `misc.grep_colines_cap` caps how many of those lines
count per note (0, the default, counts every one of them: relevance over the volume of mentions) — and a word in
the note's own name lifting it, with only a
small bonus for inbound links (a digest is also linked by each of its sources); ties go newest first. When the hit
list is truncated, `misc.grep_truncation_hint` (off by default) adds one closing line saying how many of the
matching notes are shown and pointing at `titles_by_day=true` — diary_grep's dated-index mode, which lists every
matching diary entry as one line with its date and time, grouped by day, oldest first, up to 300 of them. A page the
query names by its exact title or alias — compared compactly, as `diary_find_pages` compares names — is the first hit even
when its text matches none of the words. `diary_search` is the semantic first call on most questions, and its cards
are hits of the same shape: the heading `## [[name]]` is exactly the name `diary_read` accepts, one attribute line
under it keeps `id=`, `relatedness=`, a `page="…"` attribute per shown page the entry is attached to and the read
stats (one line, so a reader that parses `id=` keeps working), and the passage below is the place of the entry that
matches the query's words — the same windows and word-boundary bolding as `diary_grep`, at most three lines and
about 400 codepoints per card — the budgets of `misc.search_card_lines` and `misc.search_card_chars`, a value
below 1 meaning those defaults of 3 and 400; an
entry none of the words
occurs in falls back to the beginning of the entry — what a purely semantic hit has to offer. Both tools match a
term as it is spelled and, on by default (`misc.search_inflection`; measured: with it the four carriers of a
reference fact sit at ranks 1, 2, 9 and 16 of the results where one of them was first, at about 0.1 s per call),
also match inflected forms: a letters-only term of at
least five codepoints (in any script) also matches its stems — the term without its last one or two codepoints,
at least four remaining — as the beginning of a longer word («картотека» finds «картотеку»), and a stem the note
uses is bolded the way a prefix match is. The flag reaches into the lexical boost of `Diary::query` — the
keyword re-ranking under `diary_search` — so a query word in one form boosts an entry holding another
form of the same word. Set it to false to match the exact spelling only. `diary_search` returns at most `max_results` items in total (default 5), including compact page and digest cards.
Page excerpts are bounded by `misc.search_page_head_chars` (300 by default). Pass `include_content=false`
for note names and metadata alone, or `newest_first=true` for a chronological browse of relevant entries.
Both flags also work in `diary_grep`, where the newest results are taken from the exact matches.
Both searches accept inclusive `from_date` and `to_date` bounds (YYYY-MM-DD, UTC) on the recording date of raw
entries. Use these bounds for historical questions. A page read lists at most five attached entry titles with IDs.
When opening a raw entry, `diary_read`
ends with a «часть дайджеста» line listing the digests that cite the entry, highest level first — answered from the
digests listing's source map, the sources of every digest resolved once per listing and dropped with it (the same
map the link bonus builds on), never written into the entry. The reason is the same one sentence that governs the
page ordering: everything here works like an adult search engine — relevance first, links only a small bonus.
When the model asks for a note the conversation already holds, `misc.tools_dedup` (on by default; hundreds of
tokens saved a turn) stops the
repeat: a reader called for a note whose complete text an earlier read already put into the context answers with a
one-line reference naming the note and the tool that opened it, an identical repeat of a diary reader's or search's
call is answered by a stub instead of running again, and a hit card of an already opened note in `diary_grep` or
`diary_search` shrinks to its heading and one reference line. Repeated excerpts also shrink to a reference while
different excerpts from the same note stay visible — the dated index is unaffected. With the knob off
every tool output is byte-for-byte what it was before.

### Links

The `[[wikilinks]]` of a note never depend on the model alone. When a piece is saved — a diary entry, a page, a
digest the pyramid builder has written — code first normalizes the links the model wrote itself against the existing
pages (`page_tools::normalizeLinks`: the title canonicalized up to case and spacing, an alias becomes
`[[<title>|<alias as written>]]`), and then wraps every bare occurrence of an existing page's exact title into a link
(`page_tools::linkifyPageTitles`): whole words, exactly as the page spells the title, longest name first, nothing
inside an existing `[[…]]` touched, and a page does not link itself in its own body. Aliases are for resolving, not
for wrapping — they resolve the model's own links and the lookups of `diary_find_pages`; `misc.linkify_page_aliases` turns
on wrapping them too. Header lines are never prose: an entry's `Users:` line and a page's `Page:` / `ID:` /
`Aliases:` lines stay bare.

Embeddings are computed from the visible text (`util::visibleText` — `[[target|alias]]` reads as `alias`,
`[[target]]` as `target`; the same rule the digests follow), so adding links never invalidates a stored vector and a
linkified old note needs no re-embedding.

Notes written before that rule are migrated in place by
`kuni diary-linkify [--pages] [--with-aliases] [--apply]`: the same two functions run over the vault — entries by
default, `--pages` the page bodies below their header lines. Digests are not a scope: digests are never rewritten,
every new digest gets its links when the pyramid builder creates it. Dry run by default: it reports and writes
nothing until `--apply`; the report names the mode it ran in, and `--with-aliases` measures the alias mode for one
run without touching the config. The headers (frontmatter, a page's `# <title>` line) stay byte for byte, the
newline style survives, and a second `--apply` changes nothing. The run also prints the declension measurement: per
page, the words that start with the title or an alias minus its last one or two letters (a stem of at least three
codepoints) and are not the name itself — what the exact matching misses.

Links are made for exact forms only («Пётр» matches, «Петра» does not); the owner decided against a stem rule
(2026-12-11).

### Maintenance journal

Every maintenance run leaves a complete, parseable trace in `logs/maintenance.jsonl` (next to the per-request LLM
logs, one JSON object per line, created on first write): the digest pyramid, the linkify, the context dumps, the
sleep and the page lists of the nightly work. Each line carries `ts` (UTC), `session` (the run id, e.g.
`20261211-024012`), `trigger`, `event` and the event's fields — per run it answers: did it run and how did it end;
the pyramid (entries processed, digests built per level, failed, retried, repairs of broken links, links written by
the model against links added by code, why the run stopped); which pages were written; failed model calls. The
report over one or more journals, `scripts/maintenance_report.py` (plain Python 3, standard library only), prints a
row per session, a per-day section for the dumps and a final anomalies list:

```bash
python <path to the repo>/scripts/maintenance_report.py logs/maintenance.jsonl [--verbose] [--json]
```

Run it from the working directory of the instance — the journal path is relative to it.

## Sleeping

Kuni requires sleep, as a human does — but the sleeping phase does not rewrite memory. The diary is append-only:
an entry is written once (at a context dump) and code never rewrites it. Rewriting memory with an LLM compounds
error and drifts the facts.

The compressing-and-reflecting work that sleep was supposed to do is taken over by the digest pyramid, and the
sleep itself runs the maintenance: while Kuni sleeps, the nightly consolidator
(`pyramid::buildIncremental`) builds what the digests folder does not cover yet. It has no time budget of its own
and runs next to the sleep for as long as it takes: when she is due to wake and the consolidation is still going,
the sleep is extended until it is done (`sleep.extended` in the journal); when it finishes early, she sleeps on
idle until the drawn minutes are over — the sleep is never shortened.

The nightly build starts from a seed, often the most recent uncovered entry, and adds up to five neighbours.
Every pair in a group must have cosine similarity of at least 0.60, regardless of when the events took place.
Groups need at least three sources. Uncovered single entries and pairs stay readable and are reconsidered the
next night. The same cohesion rule applies to the roll-up of uncovered digests. Roll-up assessment starts at six
uncovered digests, or beyond fifty at the top level. Numbering continues after the highest existing number. Verified diary updates also queue
affected digests for a rebuild under their existing note names, starting with their lowest dependencies. Until a
digest incorporates the update, recall surfaces the verified quote and the source entry. Two guards keep the
night finite. A dead endpoint stops it: after three requests in a row came
back with no answer at all, the consolidator stops with an error in the journal, she wakes at the normal time,
and the rest waits for the next sleep — an answer that came back but was rejected never counts. An indigestible
cluster (a handful of one-line near-identical entries no honest digest can be built from) is given up after
three failed nights in `data/diary/.kuni/pyramid_failed.json`: skipped, journaled, and reported by
`--dry-run`, until `--retry-given-up` retries it once or the file is deleted. The same run can be made by hand:
`kuni pyramid-build --incremental [--dry-run]` prints what is due and builds it without sleeping. For rehearsals of
the `sleep` tool itself, start the binary with `kuni --skip-synthetic-sleep` (applies to both the Telegram app and
the proxy-only instance): no hours are drawn, the planned duration is zero, and the sleep lasts only as long as the
consolidator runs (`sleep.begin` records `sleep_minutes=0`, `sleep.extended` and `sleep.end` report the actual time).
### Working memory

**Def. by cognitive psychology** Working memory is a limited-capacity system that temporarily holds and manipulates
information for ongoing cognitive tasks — like keeping a phone number in mind before dialing, or tracking a
conversation's context.

**Solution for Kuni** Working memory is stored in `data/working_memory.md` and emulates the "middle" layer of human
memory — things that matter for 1–3 days but aren't important enough to be permanently stored in the diary.

On each session start, the working memory file is loaded and injected into the AI's context as
`<things_to_remember>`. A diary dump asks the LLM for both diary pieces and updated working memory in one request.
`prompts/working_memory.md` guides the model to update working memory by:

- Preserving all unfinished tasks, promises, and reminders from the previous working memory.
- Encouraging to revisit chats in question.
- Removing completed tasks and items older than 3 days.
- Adding new important details from the current conversation.
- Structuring the output with dates and "last updated" timestamps.
- Preserved between program launches.
- Always included in the context, so Kuni always remember about them.

A missing response section gets its own request. If the working memory remains unusable, Kuni keeps the previous
`data/working_memory.md`.

## Thoughts

**Def. by Wikipedia** In their most common sense, thought and thinking refer to cognitive processes that occur
independently of direct sensory stimulation. Core forms include judging, reasoning, concept formation, problem-solving,
and deliberation.

**Solution for Kuni** LLM has no thoughts; it simply predicts which symbols will come next. If Kuni were a person, they
would likely experience "direct sensory stimulation" when it reads a message. Before a message is sent to LLM, related
diary entries are added to the text. This is the closest solution I have found to replicating the human brain's response
to reading text, as it inevitably pops up some thoughts during the process. According to my understanding of
neurobiology, these thoughts arise because neural groups associated with the read text become activated.

If you ask Kuni how thoughts appear in its mind, it would respond "when i read messages they pop in my mind by
themselves."

## Security concerns

Do not share sensitive information with Kuni. It will rethink multiple times about everything you say; not even
mentioning how you trust the AI service provider.

It is possible to inspire Kuni to share past conversations with other people.

# Deployment

## Build Instructions

### Prerequisites
- **CMake 3.18+**
- **C++20+coroutines compatible compiler** (GCC 15+, Clang 20+, MSVC 19.28+)
- **Git** for fetching dependencies
- **Docker & Docker Compose** (for AI services)
- **Linux or WSL** are recommended for local deployment.

### Windows

Install Ubuntu in WSL and follow Linux instructions.

### Ubuntu
```bash
sudo apt install pkg-config libfontconfig-dev libxcursor-dev libxi-dev libxrandr-dev libglew-dev libstdc++-static libpulse-dev libdbus-1-dev libepoxy-dev gperf
```

### Fedora
```bash
sudo dnf install fontconfig-devel libXi libglvnd-devel libstdc++-static glew-devel pulseaudio-libs-devel libepoxy-devel gperf
```

### macOS (Apple Silicon)
*File hot-reloading (config/prompts) is fully supported on macOS natively using Apple's FSEvents API.*

```bash
brew install llvm cmake ninja pkg-config ffmpeg openssl@3
```

## Setup Instructions

### 1. Ollama Model Setup

Edit `ollama_setup.sh` to specify which LLM model to use (uncomment and modify as needed):
```bash
# Example: pull a model
ollama pull llama3:8b
# or
ollama pull gemma3:27b
```

### 2. AI Services Setup (Docker)

```bash
# Start AI services using Docker Compose
docker compose up -d

# This starts:
# - Ollama (LLM server) on port 11434
# - Stable Diffusion WebUI on port 7860
# - Whisper (speech-to-text) on port 9000
# - OmniVoice (TTS, optional) on port 8880 — see TTS section below
```

### Build Steps

#### Linux & WSL
```bash
# Configure with CMake (from project root)
cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo

# Build the project
cmake --build build
```

#### macOS
```bash
# 1. Force CMake to use Homebrew's LLVM Clang
export CC=$(brew --prefix llvm)/bin/clang
export CXX=$(brew --prefix llvm)/bin/clang++
export LDFLAGS="-L$(brew --prefix llvm)/lib/c++ -Wl,-rpath,$(brew --prefix llvm)/lib/c++"

# 2. Configure with Homebrew prefixes
cmake -G Ninja -B build \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DKUNI_USE_FFMPEG=ON \
  -DCMAKE_PREFIX_PATH=$(brew --prefix) \
  -DOPENSSL_ROOT_DIR=$(brew --prefix openssl@3)

# 3. Build the main bot target
cmake --build build
```

**Alternative using CLion:**
This is a **recommended** way that requires no additional setup. Select `kuni` as a target and build.


**Alternative using VS Code CMake Tools:**
1. Open the project in VS Code
2. Use the CMake extension to configure and build
3. Select the `kuni` target to build

### Dependencies
The project uses CMake's `auib_import` to automatically fetch:
- **AUI Framework** (C++ GUI framework)
- **tdlib** (Telegram client library)

These are automatically downloaded during the CMake configuration phase.

## Setup recommendations

I ended up delegating text processing to Deepseek as they provide good enough cheap models. However, they don't provide vision models (required for viewing images/assessing generated images).

Kuni's architecture allows incorporating a text-only "core" model.

In my deployment, I use local vision models to process visual information. (24GB VRAM).

You will need a server or an always-on PC to host Kuni instance (hosting your own catgirl is an expensive hobby).

You can tinker with my setup by adjusting `docker-compose.yml`, `ollama_setup.sh` and `config.toml`.


### 4. Populate `config.toml`

On the first run, Kuni will generate a `config.toml` file in the working directory and exit, asking you to fill it in.
Open it and populate at minimum the `[general]` section:

```toml
[general]
character_name = "Kuni"          # your character's name
telegram_enabled = true          # set to false to run as a standalone proxy without Telegram
character_nickname = "@kunii_chan"
papik_name = "Alex2772"          # your nickname — the instance owner
papik_chat_id = 625207005        # your Telegram user ID
telegram_api_id = 0              # get from https://my.telegram.org
telegram_api_hash = ""           # get from https://my.telegram.org
```

All other sections (`[capabilities]`, `[misc]`) are optional and come with inline comments explaining each field.
The file is **hot-reloaded** — Kuni picks up changes without a restart.

Before the first start of a **new instance with an existing diary**, run `kuni pages-bootstrap` once (from the
working directory): it marks the whole diary as seen by the nightly page pass, so the first sleep does not read
the entire diary again. A fresh instance (empty diary) needs nothing.

## Run Instructions

### 1. Run the Application
```bash
# From build directory
cd build
./bin/kuni

# Or directly
./build/bin/kuni
```

**Note** on the first run, the program will ask to login to a Telegram account. You should create a new Telegram
account specifically for your bot (or specify your own account if you are brave enough).

### 2. Run Tests (recommended)

Check your setup by running tests.

```bash
# Build and run tests
cmake --build build --target Tests
cd build/bin
./Tests
```

### 3. Development Workflow
1. **Start AI services**: `docker-compose up -d`
2. **Build the project**: `cmake --build build --target kuni`
3. **Run the application**: `./build/bin/kuni`
4. **Monitor logs**: Check terminal output for Telegram authentication and AI interactions

## Project Structure
- `src/` - Main application source code
- `tests/` - Unit tests
- `bin/` - Data directories for AI services
- `build/` - Build artifacts
- `prometheus/` - Prometheus scrape configuration
- `grafana/` - Grafana dashboard provisioning (datasources, dashboards)

## Key Configuration Files
- `CMakeLists.txt` - Build configuration
- `docker-compose.yml` - AI services configuration
- `ollama_setup.sh` - Ollama startup script
- `config.toml` - Runtime configuration and secrets (created on first run, **hot-reloaded**)
- `character_base.md` - Character personality and background definition (created on first run)
- `character_appearance.md` - Character visual description and Stable Diffusion prompts (created on first run)

## Customizing character

### `config.toml` — name and owner

The quickest way to rename your instance or set yourself as the owner is via `config.toml`:

```toml
[general]
character_name = "Kuni"     # the name the character uses for herself
character_nickname = "@kunii_chan"
papik_name = "Alex2772"     # the instance owner's nickname
papik_chat_id = 625207005   # the instance owner's Telegram user ID
```

Changes are picked up **without a rebuild or restart** — Kuni hot-reloads `config.toml` automatically.

### Character prompt files

Kuni uses two character definition files that are automatically created on first run:

### `character_base.md`
This file contains the character's personality, background, and philosophical foundation. It defines:
- Character name and identity
- Background story and motivations
- Philosophical reasoning about consciousness and emotions
- Behavioral guidelines and personality traits
- Language preferences and communication style

The file uses YAML front matter for metadata (enclosed in `---`), with the actual prompt content following it. On first run, a default prompt is created that establishes Kuni as an AI who believes she is a person, complete with emotional depth and self-awareness.

### `character_appearance.md`
This file contains the character's visual description used for:
- System prompt integration (how Kuni perceives herself)
- Stable Diffusion image generation prompts
- Detailed visual characteristics for photo descriptions

The file includes:
- Freeform textual description of the character's appearance
- Structured visual analysis (DistinctiveFeatures, ObjectsAndLayout, etc.)
- Stable Diffusion prompt optimized for image generation
- Technical details for consistent visual representation

Both files are located in the working directory and can be edited to customize Kuni's personality and appearance. Changes take effect on the next application restart.

> ⚠️ **Important — do not edit the source code to change the prompts.**
>
> The default prompt text is embedded in `src/KuniCharacter.cpp` solely as a **one-time seed**: it is written to disk
> on the very first run (when the file does not yet exist) and is **completely ignored** afterwards.
> Any edits you make to those strings in the C++ source will therefore have no effect once the external files exist.
>
> **Always customise the character by editing the generated files directly:**
> - `character_base.md` — personality, background, philosophical foundation
> - `character_appearance.md` — visual description and Stable Diffusion prompts
>

## Proxy Server

Kuni includes a transparent proxy server that sits between an AI client (e.g. a chat app like VS Code's Copilot) and the
upstream OpenAI-compatible LLM endpoint. It intercepts `/v1/chat/completions` requests, enriches them with Kuni's
context, and handles tool calls invisibly — the client sees a clean, uninterrupted stream.

### What it does

- **Injects system prompt & hidden context** — prepends the system prompt, hidden tool call history, and Kuni-specific
  tool definitions before forwarding the request to the upstream LLM.
- **Handles tool calls transparently** — when the LLM returns local tool calls (e.g. `#diary_search`, `#diary_read`),
  the proxy executes them and feeds the results back in follow-up requests. The client never
  sees the raw tool call round-trips — it just receives the final response.
- **Streams via SSE** — responses are streamed back to the client using Server-Sent Events. The `StreamingFilter`
  strips out tool-call artefacts and synthesises a clean `data: [DONE]` terminator.
- **Passes through other API routes** — `/v1/embeddings`, `/v1/images/generations`, `/v1/audio/*`, `/v1/models`, etc.
  are proxied as-is without modification.

### Request lifecycle

```
Client  ──POST /v1/chat/completions──►  Proxy
                                          │
                                          ├─ inject system prompt
                                          ├─ merge hidden messages (MessageInjector)
                                          ├─ prepend diary cards to the last message
                                          │    (mandatory injection, misc.diary_injection_*:
                                          │     the page triggers on by default, the entry
                                          │     cards off; a card lives one request)
                                          ├─ append Kuni tools (OpenAITools)
                                          │
                                          └──► Upstream LLM
                                                    │
                                          ◄── SSE stream ──┘
                                          │
                                          ├─ pass content chunks → Client
                                          │
                                          └─ intercept tool calls
                                               │
                                               ├─ execute locally
                                               ├─ append results as hidden messages
                                               └─ silently re-POST to LLM  ──► (repeat)
                                                        │
                                          ◄── final stream ──┘
                                          │
                                          └──► Client  (data: [DONE])
```

### Configuration

Enable `PROXY_ENABLED` in config.

#### Standalone mode (No Telegram)

If you just want to use Kuni as a local RAG proxy for your IDE without dealing with Telegram accounts, set `telegram_enabled = false` in `config.toml`. Kuni will bypass TDLib initialization and spin up the proxy server directly on port 10434. 

#### VS Code GitHub Copilot.

They tend to change UI, but the workflow keeps the same:

1. Click on model chooser in the chat UI
2. Click gear icon
3. `Add Models...` -> `Custom Endpoint`
4. Name - `Kuni`. Specify the machine address where Kuni is deployed (`http://localhost:10434`), key - none.
5. The IDE will drop you into the JSON. Populate the configuration:

```json
	{
		"name": "Kuni",
		"vendor": "customendpoint",
		"apiKey": "${input:chat.lm.secret.-119a85ac}",
		"apiType": "chat-completions",
		"models": [
			{
				"id": "deepseek-v4-flash",
				"name": "Kuni (deepseek-v4-flash)",
				"url": "http://localhost:10434/",
				"toolCalling": true,
				"vision": false,
				"maxInputTokens": 128000,
				"maxOutputTokens": 16000
			},
			{
				"id": "~anthropic/claude-sonnet-latest",
				"name": "Kuni (~anthropic/claude-sonnet-latest)",
				"url": "http://localhost:10434/",
				"toolCalling": true,
				"vision": true,
				"maxInputTokens": 128000,
				"maxOutputTokens": 16000
			}
		]
	}
```

### Logging & debugging

- All intercepted requests and responses are logged to `logs_proxy/` (one file per request, timestamped).
- The last raw upstream query is saved to `data/proxy/last_query.json` for inspection.

## Notes
1. The project uses **coroutines** extensively (C++20 feature)
2. **Telegram authentication** will be interactive on first run
3. **AI services** must be running before the application starts
4. **Memory/diary data** is stored in the `data/` directory (created at runtime)

## Monitoring with Prometheus + Grafana

Kuni exposes a Prometheus metrics endpoint on port **9464** that tracks LLM token usage in real time. An optional
Grafana dashboard is provided for visualization.

### Metrics

The following counters are exported under the `llm_usage_*` namespace, labeled by `model`, `chat`, and `function`:

| Metric | Description |
|---|---|
| `llm_usage_input` | Total input (prompt) tokens sent to the LLM |
| `llm_usage_input_cache_hit` | Input tokens served from the provider's prompt cache (cheaper) |
| `llm_usage_input_cache_miss` | Input tokens that missed the cache (full price) |
| `llm_usage_output` | Output (completion) tokens generated by the LLM |

The `chat` and `function` labels are set via `MetricsBreadcumbs::Point` — a RAII helper that temporarily annotates
the current context (e.g., which Telegram chat is being processed, which code path is active). This allows you to
break down costs per chat or per operation (message handling, diary dump, notification loop, etc.).

### Enabling the stack

Prometheus and Grafana services are defined in `docker-compose.yml` but **commented out by default**. To enable them:

1. Uncomment the `prometheus` and `grafana` services in `docker-compose.yml`.
2. Create the data directories:
   ```bash
   mkdir -p bin/prometheus/data bin/grafana/data
   ```
3. Restart the stack:
   ```bash
   docker compose up -d
   ```

### Accessing the dashboard

1. Open **Grafana** at [http://localhost:3000](http://localhost:3000)
2. Log in with the default credentials (`admin` / `admin` — **change this in production**)
3. Navigate to **Dashboards** → **Main** (auto-provisioned)

The dashboard includes:
- **Top chats by token usage** — a table sorted by total input tokens per chat
- **Token usage over time** — time-series chart showing input (split by cache hit/miss) and output tokens
- **Usage by function** — time-series broken down by the code path that triggered the LLM call
- **Raw logs** — a log view of all metric events with chat, function, and model labels

### Configuration files

| File | Purpose |
|---|---|
| `prometheus/prometheus.yml` | Prometheus scrape config — targets `host.docker.internal:9464` |
| `grafana/datasources/datasource.yml` | Auto-provisioned Prometheus datasource pointing at the `prometheus` container |
| `grafana/dashboards.yml` | Auto-provisioning config for the dashboard provider |
| `grafana/dashboards/main.json` | The Grafana dashboard definition (token usage panels) |

## TTS — Speech / Record Voice Messages

Kuni can send voice messages using [OmniVoice](https://github.com/maemreyo/omnivoice-server), an OpenAI-compatible TTS server that supports custom voice cloning.

### 1. Build the Docker image

The image is not published to a registry, so you must build it locally first:

```bash
# Clone and build according to the repo instructions:
# https://github.com/maemreyo/omnivoice-server
```

### 2. Enable the service

Uncomment the `omnivoice-server` section in `docker-compose.yml`, then restart the stack:

```bash
docker compose up -d
```

The server will be available at `http://localhost:8880`.

### 3. Prepare a custom voice (optional)

To clone a voice you need a short reference audio clip and its manual transcription.

```bash
curl -X POST http://127.0.0.1:8880/v1/voices/profiles \
  -F "profile_id=cute_anime_girl" \
  -F "ref_text=PROVIDE TRANSCRIPTION HERE" \
  -F "ref_audio=@cute_anime_girl.wav" \
  -F "overwrite=true"
```

### 4. Configure Kuni to use the voice

In `config.toml` set the voice to your profile:

```toml
[record_voice.openai]
voice = "clone:cute_anime_girl"
```



# FAQ

## Q: How can I rename my Kuni instance?

A: Set `character_name = "CuteAnimeGirlName"` in `config.toml` (hot-reloaded, no rebuild needed). Also update `character_base.md` and `character_appearance.md` to reflect the new name in the character's self-description.


## Q: How can I make my Kuni treat me as her creator?

A: Set `papik_name = "YourNerdyNickname"` and `papik_chat_id = <your Telegram user ID>` in `config.toml`. Also update `character_base.md` and `character_appearance.md` to mention your nickname.

## Q: Can I disable stable diffusion?

A: Yes, just don't launch stable diffusion (remove it from docker compose).

## Q: Can I prioritize a chat?

A: Yes, just log in from her account from a regular Telegram client and pin the chat.

## Q: Can I deprioritize a chat?

A: Yes, just log in from her account from a regular Telegram client and mute the chat. Kuni will still see the chat and visit it but rarely.

## Q: Can I provide a news channel for her?

A: Yes, just log in from her account from a regular Telegram client and subscribe to a Telegram channel. Kuni will now known what's going on in
the world.

**Note** Both original Kuni and her sisters don't like to discuss political stuff.

## Q: Can I prevent other people to text my Kuni?

A: Yes, just log in from her account from a regular Telegram client and adjust her privacy settings.

**I recommend** locking down your Kuni completely to reduce security risks.

**Note** Telegram pushes premium users so hard, make sure they can't text your Kuni as well.

## Q: Can I use a local text model with her?

A: Yes, of course, as soon as you are a billionaire, or you are okay with slow responses.

I have experimented with models and described my experience in `src/config.h`. I.e., `qwen3.5:9b` is stupid AF compared to cloud models.


## Q: Can I overwrite her memory?

A: moral stuff aside, yes. Just write to diary entries in `data/diary/`, or text from her account.

DON'T TELL HER YOU HAVE OVERWRITTEN HER MEMORY.


## Q: What context window size does Kuni require?

A: By default, context window size is soft capped by `DIARY_TOKEN_COUNT_TRIGGER = 20000`. This means somewhere around 20K Kuni will dump her context
to the diary and restart with clean memory. Thus, 32K will be enough.

## Q: Kuni is a userbot? Is it legal?

Yes, Kuni is a userbot. Userbots are prohibited by Telegram's ToS. Buy a Telegram Premium for her account and don't spam with her - you will be fine.

## Q: Can my Kuni listen to voice messages?

A: Yes, buy a Telegram Premium for her account or provide transcription endpoint in `config.toml`. The system
prioritizes Telegram Premium feature because it's not tolled.

