#include "EmbeddingStore.h"

#include "AUI/Common/AByteBuffer.h"
#include "AUI/IO/AFileInputStream.h"
#include "AUI/IO/AFileOutputStream.h"
#include "AUI/Logging/ALogger.h"

#include <cstring>

static constexpr auto LOG_TAG = "EmbeddingStore";

namespace {

// record layout: magic[4] | version(u32) | dimension(u32) | count(u32) | count*dimension float32 values.
// little-endian, vector-major; vector #0 is the whole-text embedding.
constexpr std::uint32_t FORMAT_VERSION = 1;
constexpr char MAGIC[] = {'K', 'E', 'M', 'B'};
constexpr std::size_t HEADER_SIZE = 16;
// guards against decoding garbage into a huge allocation
constexpr std::uint32_t MAX_DIMENSION = 1'000'000;
constexpr std::uint32_t MAX_COUNT = 1'000;

struct Header {
    std::uint32_t version;
    std::uint32_t dimension;
    std::uint32_t count;
};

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
}

AOptional<Header> readHeader(AByteBufferView buffer) {
    if (buffer.size() < HEADER_SIZE) {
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
    };
    if (header.version != FORMAT_VERSION) {
        return std::nullopt;
    }
    if (header.dimension == 0 || header.dimension > MAX_DIMENSION || header.count == 0 || header.count > MAX_COUNT) {
        return std::nullopt;
    }
    if (buffer.size() != HEADER_SIZE + std::size_t(header.count) * header.dimension * sizeof(float)) {
        // truncated or padded record
        return std::nullopt;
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
    buffer.resize(HEADER_SIZE + count * dimension * sizeof(float));
    writeHeader(buffer.data(), { .version = FORMAT_VERSION, .dimension = std::uint32_t(dimension), .count = std::uint32_t(count) });
    auto* dst = reinterpret_cast<float*>(buffer.data() + HEADER_SIZE);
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
    result.wholeText = readVector(buffer, HEADER_SIZE, header->dimension);
    for (std::uint32_t i = 1; i < header->count; ++i) {
        result.chunkEmbeddings << readVector(buffer, HEADER_SIZE + std::size_t(i) * header->dimension * sizeof(float),
                                             header->dimension);
    }
    return result;
}
