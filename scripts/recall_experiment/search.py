"""Read and rank an isolated copy of the Kuni vault for the recall experiment."""

import ipaddress
import json
import math
import re
import struct
import tomllib
from dataclasses import dataclass
from datetime import date
from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, Request, build_opener

import numpy as np

TOKEN = re.compile(r"[a-zа-яё0-9][a-zа-яё0-9_+-]{2,}", re.I)
STOP_WORDS = set(
    "привет если такой такая свое свою свой свои меня тебя твой твоя своей сейчас сама мое мой моя "
    "что как чем для про это она его них хочу тут вот тот одна работал работа будет ещё уже дела потом "
    "когда последний последние факт опыт найти вспомни память дневник недавно какой какая рассказал "
    "рассказывает этот".split()
)
CREDENTIAL = re.compile(
    r"(?i)(\b(?:парол[ьяюем]|password|passcode|код доступа|access code|api[_ -]?key|bearer)"
    r"\s*(?:[:=—-]\s*)?[`«\"']?)([A-Za-z0-9_./+@#%!=:-]{4,})"
)


def redact(text):
    return CREDENTIAL.sub(r"\1[redacted]", text)


def words(text):
    return {word for word in TOKEN.findall(text.casefold()) if word not in STOP_WORDS and not word.isdigit()}


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, message, headers, new_url):
        return None


class LocalModels:
    def __init__(self, config):
        general = tomllib.loads(config.read_text())["general"]
        self.config = {key: general[key] for key in ("llm_diary", "embedding")}
        self.opener = build_opener(ProxyHandler({}), NoRedirect())
        for model in self.config.values():
            url = urlsplit(model["endpoint"]["baseUrl"])
            if url.scheme not in {"http", "https"} or not url.hostname:
                raise ValueError("An HTTP endpoint is required")
            if url.hostname != "localhost":
                try:
                    address = ipaddress.ip_address(url.hostname)
                except ValueError:
                    raise ValueError("Use localhost or a private IP address for the lab models") from None
                if not address.is_private:
                    raise ValueError("The experiment requires local or private model endpoints")

    def request(self, group, route, **fields):
        config = self.config[group]
        endpoint = config["endpoint"]
        headers = {"Content-Type": "application/json"}
        if endpoint.get("bearerKey"):
            headers["Authorization"] = "Bearer " + endpoint["bearerKey"]
        body = json.dumps({"model": config["model"], **fields}).encode()
        request = Request(endpoint["baseUrl"].rstrip("/") + "/" + route, body, headers)
        with self.opener.open(request, timeout=100) as response:
            return json.load(response)

    def embed(self, queries):
        rows = self.request("embedding", "embeddings", input=queries)["data"]
        matrix = np.asarray([row["embedding"] for row in sorted(rows, key=lambda row: row["index"])], dtype=np.float32)
        return matrix / np.maximum(np.linalg.norm(matrix, axis=1, keepdims=True), 1e-8)


def read_note(path):
    text = path.read_text(errors="replace")
    if text.startswith("---\n"):
        end = text.find("\n---\n", 4)
        if end >= 0:
            return text[4:end], text[end + 5:].strip()
    return "", text.strip()


def entry_id(header, fallback):
    if header.lstrip().startswith("{"):
        try:
            data = json.loads(header)
        except ValueError:
            pass
        else:
            if isinstance(data, dict) and data.get("id"):
                return str(data["id"])
    match = re.search(r"(?m)^id:\s*[\"']?([^\s\"']+)", header)
    return match[1] if match else fallback


def note_date(path):
    match = re.match(r"(20\d\d-\d\d-\d\d)", path.stem)
    if match:
        try:
            return date.fromisoformat(match[1])
        except ValueError:
            pass
    return None


def read_vector(path, dimension):
    if not path.is_file():
        return None
    data = path.read_bytes()
    if len(data) < 16 or data[:4] != b"KEMB":
        return None
    version, width, count = struct.unpack_from("<III", data, 4)
    if version not in (1, 2) or width != dimension or not count:
        return None
    offset = 24 if version == 2 else 16
    if len(data) < offset + width * 4:
        return None
    return np.frombuffer(data, dtype="<f4", offset=offset, count=width)


@dataclass(frozen=True)
class Note:
    kind: str
    key: str
    title: str
    body: str
    date: date | None


class DiarySearch:
    def __init__(self, vault, models, as_of):
        self.models = models
        self.as_of = as_of
        self.notes = []
        self.postings = {}
        dimension = models.embed(["diary"])[0].size
        vectors = []
        keys = set()
        embedding_dir = vault / ".kuni" / "embeddings"
        for folder, kind in ((vault, "entry"), (vault / "pages", "page"), (vault / "digests", "digest")):
            for path in sorted(folder.glob("*.md")):
                header, body = read_note(path)
                if kind == "entry":
                    vector_name = entry_id(header, path.stem)
                elif kind == "page":
                    vector_name = "page/" + path.stem
                else:
                    vector_name = path.stem.split(" ", 1)[0]
                key = kind + ":" + vector_name
                if key in keys:
                    key += ":" + path.stem
                keys.add(key)
                index = len(self.notes)
                self.notes.append(Note(kind, key, path.stem, body, note_date(path)))
                parts = Path(vector_name).parts
                if Path(vector_name).is_absolute() or ".." in parts or "\\" in vector_name:
                    vector = None
                else:
                    vector = read_vector(embedding_dir / (vector_name + ".bin"), dimension)
                vectors.append(vector if vector is not None else np.zeros(dimension, dtype=np.float32))
                for word in words(path.stem + " " + body):
                    self.postings.setdefault(word, []).append(index)
        if not vectors:
            raise ValueError("No Markdown notes found in the copied vault")
        self.matrix = np.stack(vectors)
        norms = np.linalg.norm(self.matrix, axis=1, keepdims=True)
        self.vector_count = int((norms[:, 0] > 0).sum())
        self.matrix /= np.maximum(norms, 1e-8)
        self.postings = {word: np.asarray(indices, dtype=np.int32) for word, indices in self.postings.items()}

    def canonical_anchor(self, anchor):
        return self.page_mentioned_in(anchor) or anchor

    def page_mentioned_in(self, text):
        folded = text.casefold()
        links = set(re.findall(r"\[\[([^\]|#]+)(?:[^\]]*)\]\]", folded))
        titles = {note.title for note in self.notes if note.kind == "page" and len(note.title) >= 4
                  and re.search(r"(?<!\w)" + re.escape(note.title.casefold()) + r"(?!\w)", folded)}
        linked_titles = {title for title in titles if title.casefold() in links}
        if len(linked_titles) == 1:
            return next(iter(linked_titles))
        return next(iter(titles)) if len(titles) == 1 else None

    def rank(self, query, query_vector, anchor="", recent=False, limit=32):
        semantic = self.matrix @ query_vector
        lexical = np.zeros(len(semantic), dtype=np.float32)
        total = 0
        for word in words(query):
            references = self.postings.get(word)
            if references is not None:
                weight = math.log((len(semantic) + 1) / (len(references) + 1))
                lexical[references] += weight
                total += weight
        scores = semantic + 0.20 * lexical / max(1, total)
        candidates = range(len(scores))
        if anchor:
            components = re.findall(r"[^\W_]+", anchor, re.UNICODE)
            if not components:
                return []
            pattern = re.compile(r"(?<!\w)" + r"[\s_–—-]+".join(map(re.escape, components)) + r"(?!\w)", re.I)
            candidates = [i for i, note in enumerate(self.notes) if pattern.search(note.title + " " + note.body)]
        if recent:
            dated = [(i, (self.as_of - self.notes[i].date).days) for i in candidates if self.notes[i].date]
            for window in (7, 30):
                pool = [i for i, age in dated if 0 <= age <= window]
                if len(pool) >= 2:
                    candidates = pool
                    break
            for i, age in dated:
                if age >= 0:
                    scores[i] += 0.045 * math.exp(-age / 14)
        return [(self.notes[i], float(scores[i])) for i in sorted(candidates, key=lambda i: -scores[i])[:limit]]

    def passages(self, query, seen, anchor="", recent=False, excerpt_query=None):
        query_vector = self.models.embed([query])[0]
        candidates = []
        by_kind = {}
        for note, score in self.rank(query, query_vector, anchor, recent):
            if note.key in seen or by_kind.get(note.kind, 0) >= (12 if note.kind == "entry" else 6):
                continue
            by_kind[note.kind] = by_kind.get(note.kind, 0) + 1
            candidates.extend((note, score, part) for part in excerpts(note, excerpt_query or query))
            if len(candidates) >= 36:
                break
        ranked = []
        for offset in range(0, len(candidates), 18):
            batch = candidates[offset:offset + 18]
            vectors = self.models.embed([redact(note.title) + "\n" + text for note, _, text in batch])
            for (note, prior, text), similarity in zip(batch, vectors @ query_vector):
                ranked.append((0.7 * float(similarity) + 0.3 * prior, note, text))
        cards = []
        for score, note, text in sorted(ranked, key=lambda row: -row[0]):
            if note.key in seen:
                continue
            seen.add(note.key)
            cards.append({"source": note.key, "kind": note.kind, "title": redact(note.title),
                          "date": note.date.isoformat() if note.date else "", "score": round(score, 4), "excerpt": text})
            if len(cards) == 6:
                break
        return cards


def excerpts(note, query):
    parts = []
    for line in note.body.splitlines():
        line = line.strip()
        if len(line) < 35 or re.match(
            r"(?i)^(?:#{1,6} |\*\*[^*]+\*\*$|[-*] ?(?:topics|entities|retrieval cues|date|source|time):|[\[<]tool|runSubagent\()",
            line,
        ):
            continue
        parts.extend(item for item in re.split(r"(?<=[.!?…])\s+(?=[А-ЯA-Z«“])", line) if len(item) >= 35)
    if not parts:
        parts = [note.body[:440]]
    passages = {redact(" ".join(parts[i:i + 2]))[:460] for i in range(len(parts))}
    topic_words = words(query)
    return sorted(passages, key=lambda text: (-len(topic_words & words(text)), text))[:2]
