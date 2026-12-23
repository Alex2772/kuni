#include "EmbeddingStore.h"

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"
#include "AUI/Logging/ALogger.h"

#include <cstring>

static constexpr auto LOG_TAG = "EmbeddingStore";

namespace {

// record layout, little-endian, vector-major; vector #0 is the whole-text embedding.
//   version 1: magic[4] | version(u32) | dimension(u32) | count(u32) | count*dimension float32 values
//   version 2: magic[4] | version(u32) | dimension(u32) | count(u32) | fingerprint(u64) | count*dimension float32 values
// The fingerprint is EmbeddingStore::fingerprint of the exact embedding input the vector #0 was computed over.
// Version 1 records carry none: they are read as they are and are valid only until their note changes
// (EmbeddingStore::isCurrent); `kuni diary-migrate` stamps them without any model call.
constexpr std::uint32_t FORMAT_VERSION = 2;
constexpr char MAGIC[] = {'K', 'E', 'M', 'B'};
constexpr std::size_t HEADER_SIZE_V1 = 16;
constexpr std::size_t HEADER_SIZE_V2 = 24;
// guards against decoding garbage into a huge allocation
constexpr std::uint32_t MAX_DIMENSION = 1'000'000;
constexpr std::uint32_t MAX_COUNT = 1'000;

struct Header {
    std::uint32_t version;
    std::uint32_t dimension;
    std::uint32_t count;
    std::uint64_t fingerprint;
};

std::size_t headerSizeFor(std::uint32_t version) { return version == 1 ? HEADER_SIZE_V1 : HEADER_SIZE_V2; }

void writeHeader(char* dst, const Header& header) {
    std::memcpy(dst, MAGIC, sizeof(MAGIC));
    const std::uint32_t fields[] = {header.version, header.dimension, header.count};
    for (std::size_t i = 0; i < std::size(fields); ++i) {
        const auto value = fields[i];
        dst[4 + i * 4 + 0] = static_cast<char>(value & 0xff);
        dst[4 + i * 4 + 1] = static_cast<char>((value >> 8) & 0xff);
        dst[4 + i * 4 + 2] = static_cast<char>((value >> 16) & 0xff);
        dst[4 + i * 4 + 3] = static_cast<char>((value >> 24) & 0xff);
    }
    for (std::size_t i = 0; i < sizeof(header.fingerprint); ++i) {
        dst[HEADER_SIZE_V1 + i] = static_cast<char>((header.fingerprint >> (i * 8)) & 0xff);
    }
}

AOptional<Header> readHeader(AByteBufferView buffer) {
    if (buffer.size() < HEADER_SIZE_V1) {
        return std::nullopt;
    }
    const auto* bytes = reinterpret_cast<const unsigned char*>(buffer.data());
    if (std::memcmp(bytes, MAGIC, sizeof(MAGIC)) != 0) {
        return std::nullopt;
    }
    auto field = [&bytes](std::size_t i) {
        return std::uint32_t(bytes[4 + i * 4 + 0]) | (std::uint32_t(bytes[4 + i * 4 + 1]) << 8) |
               (std::uint32_t(bytes[4 + i * 4 + 2]) << 16) | (std::uint32_t(bytes[4 + i * 4 + 3]) << 24);
    };
    Header header {
      .version = field(0),
      .dimension = field(1),
      .count = field(2),
      .fingerprint = 0,
    };
    if (header.version != 1 && header.version != FORMAT_VERSION) {
        return std::nullopt;
    }
    if (header.dimension == 0 || header.dimension > MAX_DIMENSION || header.count == 0 || header.count > MAX_COUNT) {
        return std::nullopt;
    }
    if (buffer.size() != headerSizeFor(header.version) + std::size_t(header.count) * header.dimension * sizeof(float)) {
        // truncated or padded record
        return std::nullopt;
    }
    // the fingerprint sits past the size-checked header: a short buffer claiming the new version never reaches here
    if (header.version == FORMAT_VERSION) {
        for (std::size_t i = 0; i < sizeof(header.fingerprint); ++i) {
            header.fingerprint |= std::uint64_t(bytes[HEADER_SIZE_V1 + i]) << (i * 8);
        }
    }
    return header;
}

std::valarray<double> readVector(AByteBufferView buffer, std::size_t offset, std::size_t dimension) {
    std::valarray<double> result(dimension);
    for (std::size_t i = 0; i < dimension; ++i) {
        float value = 0;
        std::memcpy(&value, buffer.data() + offset + i * sizeof(float), sizeof(float));
        result[i] = value;
    }
    return result;
}

}   // namespace

std::uint64_t EmbeddingStore::fingerprint(AStringView input) {
    // the offset basis and the prime of FNV-1a 64
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (char c : input.bytes()) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(c));
        hash *= 0x100000001b3ull;
    }
    return hash;
}

bool EmbeddingStore::isCurrent(const Record& record, std::uint64_t fingerprintOfInput, std::int64_t noteModifiedAt) {
    if (record.inputFingerprint != 0) {
        return record.inputFingerprint == fingerprintOfInput;
    }
    // an old-format record says nothing about its input: it is trusted only while its note has not changed since
    // the record was written. Both times of 0 (nothing on disk to compare) leave the record adopted.
    return noteModifiedAt <= 0 || record.storedAt <= 0 || noteModifiedAt <= record.storedAt;
}

std::valarray<double> EmbeddingStore::storedPrecision(std::valarray<double> embedding) {
    for (double& component : embedding) {
        component = static_cast<double>(static_cast<float>(component));
    }
    return embedding;
}

void EmbeddingStore::store(AStringView id, const Record& record) const {
    if (record.wholeText.size() == 0) {
        // vector #0 (the whole-text embedding) is mandatory in a record; chunks only ride along with it.
        return;
    }
    const auto dimension = record.wholeText.size();
    const auto count = 1 + record.chunkEmbeddings.size();
    for (const auto& chunk : record.chunkEmbeddings) {
        if (chunk.size() != dimension) {
            ALogger::warn(LOG_TAG) << "store: chunk embedding dimension mismatch (" << chunk.size() << " != " << dimension
                                   << "), skipping the record of " << id;
            return;
        }
    }

    AByteBuffer buffer;
    buffer.resize(HEADER_SIZE_V2 + count * dimension * sizeof(float));
    writeHeader(buffer.data(),
                { .version = FORMAT_VERSION,
                  .dimension = std::uint32_t(dimension),
                  .count = std::uint32_t(count),
                  .fingerprint = record.inputFingerprint });
    auto* dst = reinterpret_cast<float*>(buffer.data() + HEADER_SIZE_V2);
    for (std::size_t i = 0; i < dimension; ++i) {
        dst[i] = static_cast<float>(record.wholeText[i]);
    }
    dst += dimension;
    for (const auto& chunk : record.chunkEmbeddings) {
        for (std::size_t i = 0; i < dimension; ++i) {
            dst[i] = static_cast<float>(chunk[i]);
        }
        dst += dimension;
    }

    // write via a temporary file so an interrupted store never leaves a half-record behind
    mDir.makeDirs();
    auto target = pathTo(id);
    // a prefixed keyspace (`page/<stem>`) is one folder deep inside the store: it may not exist yet
    target.parent().makeDirs();
    auto temp = target.string() + ".tmp";
    {
        AFileOutputStream out(temp);
        out.write(buffer.data(), buffer.size());
    }
    APath::move(APath(temp), target);
}

AOptional<EmbeddingStore::Record> EmbeddingStore::load(AStringView id) const {
    auto file = pathTo(id);
    if (!file.isRegularFileExists()) {
        return std::nullopt;
    }
    AByteBuffer buffer = AByteBuffer::fromStream(AFileInputStream(file));
    auto header = readHeader(buffer);
    if (!header) {
        // missing, empty, truncated and corrupted records are all the same for the caller: no embedding.
        ALogger::warn(LOG_TAG) << "load: unreadable record of " << id << " (" << file << ")";
        return std::nullopt;
    }
    Record result;
    result.inputFingerprint = header->fingerprint;
    result.storedAt = static_cast<std::int64_t>(file.fileModifyTime());
    const auto headerSize = headerSizeFor(header->version);
    result.wholeText = readVector(buffer, headerSize, header->dimension);
    for (std::uint32_t i = 1; i < header->count; ++i) {
        result.chunkEmbeddings << readVector(buffer, headerSize + std::size_t(i) * header->dimension * sizeof(float),
                                             header->dimension);
    }
    return result;
}
