#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

struct Error { std::string message; };

template<typename T>
using Result = std::expected<T, Error>;

template<typename... Args>
void println(std::string_view fmt, Args&&... args) {
    std::cout << std::vformat(fmt, std::make_format_args(args...)) << '\n';
}
template<typename... Args>
void println(std::FILE* f, std::string_view fmt, Args&&... args) {
    auto& stream = (f == stderr) ? std::cerr : std::cout;
    stream << std::vformat(fmt, std::make_format_args(args...)) << '\n';
}

[[nodiscard]] constexpr uint32_t readU32LE(std::span<const std::byte, 4> b) noexcept {
    uint32_t val = std::bit_cast<uint32_t>(
        std::array<std::byte,4>{b[0], b[1], b[2], b[3]});
    if constexpr (std::endian::native == std::endian::big)
        val = std::byteswap(val);
    return val;
}

struct JsonValue;
using JsonObject = std::vector<std::pair<std::string, JsonValue>>;

struct JsonValue {
    enum class Kind { Null, Bool, Number, String, Object };
    Kind        kind = Kind::Null;
    bool        b    = false;
    std::string s;
    JsonObject  obj;

    [[nodiscard]] bool isObject() const { return kind == Kind::Object; }
    [[nodiscard]] bool isString() const { return kind == Kind::String; }
    [[nodiscard]] bool isBool()   const { return kind == Kind::Bool;   }
    [[nodiscard]] bool isNumber() const { return kind == Kind::Number; }

    [[nodiscard]] const JsonValue* get(std::string_view key) const {
        auto it = std::ranges::find_if(obj,
            [key](const auto& kv) { return kv.first == key; });
        return it != obj.end() ? &it->second : nullptr;
    }
};

struct JsonParser {
    std::string_view src;
    std::size_t      pos = 0;

    void skipWs() {
        while (pos < src.size() &&
               (src[pos]==' '||src[pos]=='\t'||src[pos]=='\n'||src[pos]=='\r'))
            ++pos;
    }
    [[nodiscard]] char peek()  { skipWs(); return pos < src.size() ? src[pos] : '\0'; }
    char consume()             { return src[pos++]; }

    std::string parseString() {
        consume();
        std::string out;
        out.reserve(32);
        while (pos < src.size() && src[pos] != '"') {
            if (src[pos] == '\\') {
                ++pos;
                switch (src[pos]) {
                    case '"':  out += '"';  break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/';  break;
                    case 'n':  out += '\n'; break;
                    case 'r':  out += '\r'; break;
                    case 't':  out += '\t'; break;
                    case 'u': {
                        char hex[5]{};
                        for (int i = 0; i < 4; ++i) hex[i] = src[++pos];
                        uint32_t cp = std::stoul(hex, nullptr, 16);
                        if      (cp < 0x80)  { out += static_cast<char>(cp); }
                        else if (cp < 0x800) { out += static_cast<char>(0xC0|(cp>>6));
                                               out += static_cast<char>(0x80|(cp&0x3F)); }
                        else                 { out += static_cast<char>(0xE0|(cp>>12));
                                               out += static_cast<char>(0x80|((cp>>6)&0x3F));
                                               out += static_cast<char>(0x80|(cp&0x3F)); }
                        break;
                    }
                    default: out += src[pos];
                }
                ++pos;
            } else {
                out += src[pos++];
            }
        }
        if (pos < src.size()) ++pos;
        return out;
    }

    JsonValue parseValue() {
        JsonValue v;
        switch (peek()) {
            case '"': {
                v.kind = JsonValue::Kind::String;
                v.s    = parseString();
                break;
            }
            case '{': {
                v.kind = JsonValue::Kind::Object;
                consume();
                while (true) {
                    if (peek() == '}') { consume(); break; }
                    if (peek() == ',') { consume(); continue; }
                    auto key = parseString();
                    skipWs(); consume();
                    v.obj.emplace_back(std::move(key), parseValue());
                }
                break;
            }
            case '[': {
                int depth = 1; consume();
                while (pos < src.size() && depth > 0) {
                    if      (src[pos]=='[')  ++depth;
                    else if (src[pos]==']')  --depth;
                    else if (src[pos]=='"')  { --pos; parseString(); continue; }
                    ++pos;
                }
                break;
            }
            case 't': v.kind = JsonValue::Kind::Bool; v.b = true;  pos += 4; break;
            case 'f': v.kind = JsonValue::Kind::Bool; v.b = false; pos += 5; break;
            case 'n': v.kind = JsonValue::Kind::Null;               pos += 4; break;
            default: {
                v.kind = JsonValue::Kind::Number;
                skipWs();
                while (pos < src.size() && src[pos]!=',' && src[pos]!='}' &&
                       src[pos]!=']' && src[pos]!=' ' && src[pos]!='\n' && src[pos]!='\r')
                    v.s += src[pos++];
                break;
            }
        }
        return v;
    }
};

struct AsarArchive {
    std::ifstream file;
    JsonValue     header;
    uint64_t      dataOffset = 0;
};

[[nodiscard]] Result<AsarArchive> openAsar(const fs::path& path) {
    AsarArchive arc;
    arc.file.open(path, std::ios::binary);
    if (!arc.file)
        return std::unexpected(Error{std::format("Cannot open: {}", path.string())});

    std::array<std::byte, 8> hdr{};
    arc.file.read(reinterpret_cast<char*>(hdr.data()), 8);

    const auto first4 = std::span<const std::byte,4>{hdr.data(), 4};
    const auto last4  = std::span<const std::byte,4>{hdr.data()+4, 4};

    uint32_t outerPayload     = readU32LE(first4);
    uint32_t headerPickleSize = readU32LE(last4);

    if (outerPayload != 4)
        return std::unexpected(Error{
            std::format("Not a valid ASAR (outer pickle = {}, expected 4)", outerPayload)});

    std::array<std::byte, 4> innerHdr{};
    arc.file.read(reinterpret_cast<char*>(innerHdr.data()), 4);
    uint32_t headerStringSize = readU32LE(std::span<const std::byte,4>{innerHdr});

    std::string json(headerStringSize, '\0');
    arc.file.read(json.data(), headerStringSize);

    arc.dataOffset = 8 + headerPickleSize;

    JsonParser parser{json};
    arc.header = parser.parseValue();
    return arc;
}

static constexpr std::size_t CHUNK_SIZE = 64uz * 1024uz;

[[nodiscard]] std::string fmtBytes(uint64_t n) {
    if (n < 1024)       return std::format("{} B",  n);
    if (n < 1024*1024)  return std::format("{} KB", n / 1024);
    return std::format("{:.2f} MB", static_cast<double>(n) / (1024.0*1024.0));
}

[[nodiscard]] Result<void> extractNode(AsarArchive&     arc,
                                       const JsonValue& node,
                                       const fs::path&  outPath,
                                       const fs::path&  asarPath)
{
    std::error_code ec;

    if (const auto* files = node.get("files"); files && files->isObject()) {
        fs::create_directories(outPath, ec);
        if (ec) return std::unexpected(Error{
            std::format("mkdir failed: {} ({})", outPath.string(), ec.message())});
        for (const auto& [name, child] : files->obj)
            if (auto r = extractNode(arc, child, outPath / name, asarPath); !r)
                return r;
        return {};
    }

    if (const auto* lnk = node.get("link"); lnk && lnk->isString()) {
        if (fs::exists(outPath, ec)) fs::remove(outPath, ec);
        fs::create_symlink(lnk->s, outPath, ec);
        if (ec)
            println(stderr, "  [warn]    symlink failed: {} -> {} ({})",
                    outPath.string(), lnk->s, ec.message());
        else
            println("  [symlink] {} -> {}", outPath.string(), lnk->s);
        return {};
    }

    if (const auto* up = node.get("unpacked"); up && up->isBool() && up->b) {
        println(stderr, "  [warn]    unpacked file skipped: {}", outPath.string());
        return {};
    }

    const auto* offsetV = node.get("offset");
    const auto* sizeV   = node.get("size");
    if (!offsetV || !sizeV)
        return std::unexpected(Error{std::format("Malformed node: {}", outPath.string())});

    uint64_t fileOffset = std::stoull(offsetV->s);
    uint64_t fileSize   = sizeV->isNumber() ? std::stoull(sizeV->s) : 0;

    fs::create_directories(outPath.parent_path(), ec);

    std::ofstream out(outPath, std::ios::binary);
    if (!out)
        return std::unexpected(Error{std::format("Cannot create: {}", outPath.string())});

    std::vector<char> buf(CHUNK_SIZE);
    uint64_t remaining = fileSize;
    uint64_t readPos   = arc.dataOffset + fileOffset;

    while (remaining > 0) {
        auto toRead = static_cast<std::streamsize>(std::min(remaining, uint64_t{CHUNK_SIZE}));
        arc.file.seekg(static_cast<std::streamoff>(readPos));
        arc.file.read(buf.data(), toRead);
        auto got = arc.file.gcount();
        if (got <= 0)
            return std::unexpected(Error{std::format("Read error at offset {}", readPos)});
        out.write(buf.data(), got);
        readPos   += got;
        remaining -= got;
    }
    out.close();

    if (const auto* ex = node.get("executable"); ex && ex->isBool() && ex->b)
        fs::permissions(outPath,
            fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
            fs::perm_options::add, ec);

    println("  [file]    {}  ({})", outPath.string(), fmtBytes(fileSize));
    return {};
}

int main(int argc, char* argv[]) {
    const auto args = std::span(argv, static_cast<std::size_t>(argc));

    if (argc < 2 || std::string_view(args[1]) == "--help") {
        println("Usage: {} <archive.asar> [output-directory]", args[0]);
        return argc < 2 ? 1 : 0;
    }

    const fs::path asarPath = fs::absolute(args[1]);
    const fs::path outDir   = argc >= 3
        ? fs::absolute(args[2])
        : fs::current_path() / asarPath.stem();

    println("\nUnpacking: {}\n       To: {}\n", asarPath.string(), outDir.string());

    auto arc = openAsar(asarPath);
    if (!arc) {
        println(stderr, "\n✖  Error: {}", arc.error().message);
        return 1;
    }

    auto result = extractNode(*arc, arc->header, outDir, asarPath);
    if (!result) {
        println(stderr, "\n✖  Error: {}", result.error().message);
        return 1;
    }

    println("\n✔  Done → {}", outDir.string());
}
