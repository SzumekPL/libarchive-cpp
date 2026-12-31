#undef NDEBUG // keep asserts in Release builds
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 12
#pragma GCC diagnostic ignored "-Wdangling-pointer" // false alarms on tar({{...}}): the list lives as long as the call
#endif
#include <archive.hpp>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#ifndef _WIN32
#include <csignal>
#include <locale.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// The wrapper is compared with the raw C API on the same bytes: whole archives, archives cut at every byte and archives
// with every byte damaged must give the same entries, the same data, the same error codes and the same texts.
// Deliberate differences (fixes), each asserted below:
//  1. An error while skipping the rest of an entry comes alone. C reports it together with the next entry, which a
//     caller who goes on after the error then never sees. The raw loop here calls archive_read_data_skip itself.
//  2. After an error in read() the entry stays failed. In C the next call may give 0, the end, as if all was well.
//     When nothing more can be read, next() says errc::fatal. C repeats the first error, also "no memory".
//  3. The content of a symbolic link is empty. From a 7z C reads as many zeros as the target is long.
//  4. next() after the end gives the end again, read() without an entry std::errc::invalid_argument. C makes the archive
//     fatal in both cases.
//  5. A stale errno ENOMEM does no harm. In C a name that cannot be converted then ends the program.
//  6. Names are UTF-8 also in the "C" locale, in which this test runs.
//  7. extract() refuses what could leave the folder. C, with all its secure flags on Windows, writes through junctions
//     and takes "\abs" for a name inside the folder; on POSIX it makes a hard link to a symbolic link.
//     A hard link with content is written into its target, one to the file itself removes it, on macOS "._x" changes x.
//  8. An empty file name is an error. C takes it for standard input or output.
//  9. Writer refuses names that are empty, have a NUL or are not UTF-8, hard links in a zip or a 7z, a slash at the end
//     of a file or a link, and times that the format cannot hold. C makes folders of those, and stores other times.
// 10. Writer::close() reports a failed close of the file. C ignores it.

namespace la = libarchive;
namespace fs = std::filesystem;
using la::Bytes;
using la::Format;
using la::Type;

// Makes allocations of at least this many bytes fail. 0: none.
static std::size_t failFrom = 0;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete" // false for a replaced operator new
#endif
void* operator new(std::size_t n)
{
    if (failFrom != 0 && n >= failFrom)
        throw std::bad_alloc();
    if (void* p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {

int compared = 0, errors = 0, refused = 0;

Bytes bytes(std::string_view s) { return Bytes(s.begin(), s.end()); }

template <class Code>
bool is(const la::Error& e, Code code)
{
    const bool same = e.code == code && !e.message.empty();
    if (!same)
        std::fprintf(stderr, "got %s %d: %s\n", e.code.category().name(), e.code.value(), e.message.c_str());
    return same;
}

// ---- raw C ----

// Written once more than in the wrapper, on purpose: the code an error of `a` must carry when a function returned r.
std::error_code expectedCode(archive* a, int r)
{
    switch (const int e = archive_errno(a)) {
    case ENOMEM: case EIO: case ENOENT: case EACCES: case ENOSPC: case EISDIR: case ERANGE:
        return {e, std::generic_category()};
    default: return {r, la::category()};
    }
}

struct RawFile {
    std::string path;
    int type = AE_IFREG;
    std::string data = {};
    std::string target = {};
    int perm = 0644;
    std::int64_t mtime = 1'000'000'000;
};

la_ssize_t collect(archive*, void* out, const void* p, std::size_t n)
{
    const auto* b = static_cast<const std::uint8_t*>(p);
    static_cast<Bytes*>(out)->insert(static_cast<Bytes*>(out)->end(), b, b + n);
    return static_cast<la_ssize_t>(n);
}

enum class Raw { Zip, StoredZip, Tar, TarGz, TarXz, SevenZip, StoredSevenZip };

Bytes rawWrite(Raw kind, const std::vector<RawFile>& files)
{
#ifndef _WIN32
    const locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", locale_t{}), old = uselocale(utf8);
#endif
    Bytes out;
    archive* a = archive_write_new();
    switch (kind) {
    case Raw::Zip: case Raw::StoredZip: archive_write_set_format_zip(a); break;
    case Raw::SevenZip: case Raw::StoredSevenZip: archive_write_set_format_7zip(a); break;
    default: archive_write_set_format_pax_restricted(a);
    }
    if (kind == Raw::TarGz)
        assert(archive_write_add_filter_gzip(a) == ARCHIVE_OK);
    if (kind == Raw::TarXz)
        assert(archive_write_add_filter_xz(a) == ARCHIVE_OK);
    if (kind == Raw::Zip || kind == Raw::StoredZip)
        assert(archive_write_set_options(a, "hdrcharset=UTF-8") == ARCHIVE_OK);
    if (kind == Raw::StoredZip || kind == Raw::StoredSevenZip)
        assert(archive_write_set_options(a, "compression=store") == ARCHIVE_OK);
    archive_write_set_bytes_in_last_block(a, 1);
    assert(archive_write_open2(a, &out, nullptr, collect, nullptr, nullptr) == ARCHIVE_OK);
    for (const RawFile& f : files) {
        archive_entry* e = archive_entry_new();
        archive_entry_update_pathname_utf8(e, f.path.c_str()); // _set_ alone is not enough for the writers on Windows
        archive_entry_set_filetype(e, static_cast<unsigned>(f.type));
        archive_entry_set_perm(e, static_cast<unsigned short>(f.perm));
        archive_entry_set_mtime(e, static_cast<time_t>(f.mtime), 0);
        archive_entry_set_size(e, static_cast<la_int64_t>(f.data.size()));
        if (!f.target.empty())
            archive_entry_set_symlink_utf8(e, f.target.c_str());
        assert(archive_write_header(a, e) == ARCHIVE_OK);
        if (!f.data.empty())
            assert(archive_write_data(a, f.data.data(), f.data.size()) == static_cast<la_ssize_t>(f.data.size()));
        archive_entry_free(e);
    }
    assert(archive_write_close(a) == ARCHIVE_OK);
    archive_write_free(a);
#ifndef _WIN32
    uselocale(old);
    freelocale(utf8);
#endif
    return out;
}

// One thing that happened while reading an archive.
struct Event {
    std::string what; // path, type, size, mode, time, target of an entry; or its data
    std::error_code code;
    std::string text; // of an error or a warning
    bool operator==(const Event& o) const { return what == o.what && code == o.code && text == o.text; }
};

std::string describe(const std::string& path, int type, const std::string& target, bool hasSize, std::int64_t size, bool hasPerm,
                     unsigned perm, bool hasTime, std::int64_t time)
{
    return path + "|" + std::to_string(type) + "|" + target + "|" + (hasSize ? std::to_string(size) : "-") + "|" +
           (hasPerm ? std::to_string(perm) : "-") + "|" + (hasTime ? std::to_string(time) : "-");
}

const char* const kBadName = "a name in the archive cannot be converted to UTF-8"; // the wrapper's own warning

// Goes through the archive in raw C, reading (or skipping) the data; the caller has set a UTF-8 locale.
std::vector<Event> rawEvents(const Bytes& in, bool readData)
{
#ifndef _WIN32
    static const locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", locale_t{});
    const locale_t old = uselocale(utf8);
#endif
    std::vector<Event> all;
    archive* a = archive_read_new();
    archive_read_support_format_tar(a);
    archive_read_support_format_zip(a);
    archive_read_support_format_7zip(a);
    archive_read_support_filter_gzip(a);
    archive_read_support_filter_xz(a);
    archive_read_set_options(a, "hdrcharset=UTF-8");
    const auto error = [&](const char* what, int r) {
        const char* text = archive_error_string(a);
        const std::error_code code = expectedCode(a, r);
        all.push_back({what, code, text ? text : code.message()});
    };
    archive_entry* e = archive_entry_new2(a);
    int r = archive_read_open_memory(a, in.data(), in.size());
    if (r != ARCHIVE_OK)
        error("open", r);
    bool entry = false;
    while (r != ARCHIVE_FATAL) {
        if (std::exchange(entry, false) && (r = archive_read_data_skip(a)) != ARCHIVE_OK) {
            error("skip", r);
            continue;
        }
        errno = 0;
        r = archive_read_next_header2(a, e);
        if (r == ARCHIVE_EOF)
            break;
        if (r != ARCHIVE_OK && r != ARCHIVE_WARN) {
            error("next", r);
            continue;
        }
        entry = true;
        errno = 0;
        const char* path = archive_entry_pathname_utf8(e);
        const bool hard = archive_entry_hardlink_is_set(e) != 0;
        int type = hard ? -1 : static_cast<int>(archive_entry_filetype(e));
        if (!hard && type != AE_IFREG && type != AE_IFDIR && type != AE_IFLNK)
            type = -2; // Type::Other
        const char* target = hard ? archive_entry_hardlink_utf8(e) : type == AE_IFLNK ? archive_entry_symlink_utf8(e) : "";
        const char* text = archive_error_string(a);
        const std::string warning = r == ARCHIVE_WARN ? (text ? text : "?") : path && target ? "" : kBadName;
        all.push_back({describe(path ? path : "", type, target ? target : "", archive_entry_size_is_set(e) != 0,
                                archive_entry_size(e), archive_entry_perm_is_set(e) != 0, archive_entry_perm(e),
                                archive_entry_mtime_is_set(e) != 0, archive_entry_mtime(e)),
                       {}, warning});
        if (!readData || type == AE_IFLNK)
            continue;
        std::string data;
        char buf[100];
        la_ssize_t n;
        while ((n = archive_read_data(a, buf, sizeof buf)) > 0)
            data.append(buf, static_cast<std::size_t>(n));
        all.push_back({"data " + data, {}, ""});
        if (n < 0) {
            r = static_cast<int>(n);
            error("read", r);
        }
    }
    archive_entry_free(e);
    archive_read_free(a);
#ifndef _WIN32
    uselocale(old);
#endif
    return all;
}

int rawType(Type t)
{
    switch (t) {
    case Type::File: return AE_IFREG;
    case Type::Directory: return AE_IFDIR;
    case Type::Symlink: return AE_IFLNK;
    case Type::Hardlink: return -1;
    default: return -2;
    }
}

// ---- the same with the wrapper ----

std::vector<Event> ourEvents(const Bytes& in, bool readData)
{
    std::vector<Event> all;
    auto reader = la::Reader::fromMemory(in);
    if (!reader)
        return {{"open", reader.error().code, reader.error().message}};
    for (;;) {
        errno = ENOMEM; // stale: must not matter (5)
        const auto e = reader->next();
        if (!e) {
            all.push_back({"next", e.error().code, e.error().message});
            // Stop where the raw loop does: after something fatal nothing more can be read. Any other call says so too.
            const auto again = reader->read(la::span<std::uint8_t>());
            assert(!again);
            if (e.error().code == la::errc::fatal)
                break;
            continue;
        }
        if (!*e) {
            assert(reader->next() && !*reader->next()); // (4)
            break;
        }
        const la::Entry& x = **e;
        all.push_back({describe(x.path, rawType(x.type), x.target, x.size.has_value(),
                                static_cast<std::int64_t>(x.size.value_or(0)), x.permissions.has_value(),
                                x.permissions.value_or(0), x.time.has_value(),
                                x.time.value_or(la::Time()).time_since_epoch().count()),
                       {}, x.warning});
        if (!readData)
            continue;
        std::string data;
        std::uint8_t buf[100];
        for (;;) {
            const auto n = reader->read(buf);
            if (!n || *n == 0) {
                if (x.type != Type::Symlink)
                    all.push_back({"data " + data, {}, ""});
                else
                    assert(n && data.empty()); // (3)
                if (!n) {
                    all.push_back({"read", n.error().code, n.error().message});
                    assert(is(reader->read(buf).error(), la::errc::failed)); // (2)
                }
                break;
            }
            data.append(reinterpret_cast<const char*>(buf), *n);
        }
    }
    return all;
}

// Raw C stops at the first fatal error; the wrapper's next call gives fatal again, with the first text.
std::vector<Event> cutAfterFatal(std::vector<Event> all)
{
    const auto fatal = [](const Event& e) {
        return e.code == la::errc::fatal || e.code == std::errc::not_enough_memory || e.code == std::errc::io_error;
    };
    const auto it = std::find_if(all.begin(), all.end(), fatal);
    if (it != all.end())
        all.erase(it + 1, all.end());
    return all;
}

void same(const Bytes& in)
{
    for (const bool readData : {true, false}) {
        ++compared;
        auto raw = cutAfterFatal(rawEvents(in, readData)), ours = cutAfterFatal(ourEvents(in, readData));
        for (Event& e : raw) // the wrapper skips inside next()
            if (e.what == "skip")
                e.what = "next";
        for (const Event& e : raw)
            errors += static_cast<bool>(e.code);
        if (!(raw == ours)) {
            for (const auto* list : {&raw, &ours}) {
                std::fprintf(stderr, "%s:\n", list == &raw ? "raw C" : "wrapper");
                for (const Event& e : *list)
                    std::fprintf(stderr, "  %s [%d] %s\n", e.what.c_str(), e.code.value(), e.text.c_str());
            }
            assert(!"the wrapper and C differ");
        }
    }
}

// ---- tar by hand: libarchive's writer would tidy some of the hostile names ----

struct TarEntry {
    std::string name;
    char type = '0'; // '0' file, '1' hard link, '2' symbolic link, '3' device, '5' folder, '6' pipe
    std::string link = {};
    std::string data = {};
    int mode = 0644;
    std::int64_t mtime = 1'000'000'000;
};

Bytes tar(const std::vector<TarEntry>& entries, bool end = true)
{
    Bytes out;
    const auto add = [&out](const std::string& name, char type, const std::string& link, const std::string& data, int mode,
                            std::int64_t mtime) {
        char h[512] = {};
        std::memcpy(h, name.data(), std::min<std::size_t>(name.size(), 100));
        std::snprintf(h + 100, 8, "%07o", static_cast<unsigned>(mode));
        std::snprintf(h + 108, 8, "%07o", 0u);
        std::snprintf(h + 116, 8, "%07o", 0u);
        std::snprintf(h + 124, 12, "%011o", static_cast<unsigned>(data.size()));
        std::snprintf(h + 136, 12, "%011llo", static_cast<unsigned long long>(mtime));
        std::memset(h + 148, ' ', 8);
        h[156] = type;
        std::memcpy(h + 157, link.data(), std::min<std::size_t>(link.size(), 100));
        std::memcpy(h + 257, "ustar\0" "00", 8);
        unsigned sum = 0;
        for (const char c : h)
            sum += static_cast<unsigned char>(c);
        std::snprintf(h + 148, 8, "%06o", sum);
        out.insert(out.end(), h, h + 512);
        out.insert(out.end(), data.begin(), data.end());
        out.resize((out.size() + 511) / 512 * 512);
    };
    for (const TarEntry& e : entries) {
        if (e.name.size() > 100) // GNU: the name in an entry of its own
            add("././@LongLink", 'L', "", e.name + '\0', 0644, 0);
        add(e.name, e.type, e.link, e.data, e.mode, e.mtime);
    }
    if (end)
        out.resize(out.size() + 1024);
    return out;
}

// ---- folders ----

fs::path temp; // fresh, removed at the end

void setVariable(const char* name, const std::string& value) // empty: removes it
{
#ifdef _WIN32
    assert(_putenv_s(name, value.c_str()) == 0);
#else
    assert((value.empty() ? unsetenv(name) : setenv(name, value.c_str(), 1)) == 0);
#endif
}

void writeFile(const fs::path& p, std::string_view text)
{
    std::ofstream(p, std::ios::binary).write(text.data(), static_cast<std::streamsize>(text.size()));
}
std::string readFile(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    assert(f);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// Everything below `folder` except what is in `without`: names, content, times. Links are not followed.
std::map<std::string, std::string> snapshot(const fs::path& folder, const fs::path& without)
{
    std::map<std::string, std::string> all;
    for (const fs::directory_entry& e : fs::directory_iterator(folder)) {
        const std::string name = e.path().filename().string();
        if (e.path() == without)
            continue;
        const auto time = std::to_string(fs::last_write_time(e.path()).time_since_epoch().count());
        if (fs::is_directory(e.path())) {
            all[name] = "folder " + time;
            for (const auto& [k, v] : snapshot(e.path(), without))
                all[name + "/" + k] = v;
        } else {
            all[name] = readFile(e.path()) + " " + time;
        }
    }
    return all;
}

// A folder to extract into, next to files that nothing may touch.
struct Sandbox {
    static inline int count = 0;
    fs::path base = temp / ("box" + std::to_string(++count)), dest = base / "dest";
    std::map<std::string, std::string> before;
    Sandbox()
    {
        fs::create_directories(dest);
        fs::create_directories(base / "outside");
        writeFile(base / "outside" / "secret.txt", "secret");
        before = snapshot(base, dest);
    }
    void untouched() const { assert(snapshot(base, dest) == before); }
};

constexpr la::Limits kPlenty{1 << 20, 1000};

la::Result<la::Extracted> extract(const Bytes& in, const fs::path& to, la::Limits limits = kPlenty)
{
    auto r = la::Reader::fromMemory(in);
    if (!r)
        return la::unexpected<la::Error>(r.error());
    errno = ENOMEM;
    return r->extract(to, limits);
}

// The first entry is fine; the ones after it end with this error, and nothing outside changes.
template <class Code>
void refuses(const std::vector<TarEntry>& entries, Code code)
{
    ++refused;
    const Sandbox box;
    std::vector<TarEntry> all = entries;
    all.insert(all.begin(), {"good.txt", '0', "", "good"});
    const auto r = extract(tar(all), box.dest);
    if (r || !(r.error().code == code))
        std::fprintf(stderr, "'%s' -> '%s': %s\n", entries.back().name.c_str(), entries.back().link.c_str(),
                     r ? "extracted" : r.error().message.c_str());
    assert(!r && is(r.error(), code));
    assert(readFile(box.dest / "good.txt") == "good");
    box.untouched();
}

bool makeSymlink(const fs::path& target, const fs::path& link)
{
#ifdef _WIN32
    // Not std::filesystem, which has no links in MinGW.
    return CreateSymbolicLinkW(link.c_str(), target.c_str(), (fs::is_directory(target) ? 1u : 0u) | 2u) != 0;
#else
    fs::create_symlink(target, link);
    return true;
#endif
}

bool isLink(const fs::path& p)
{
#ifdef _WIN32
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    return fs::is_symlink(p);
#endif
}

const std::string kPolish = "za\xC5\xBC\xC3\xB3\xC5\x82\xC4\x87/\xE6\x97\xA5\xE6\x9C\xAC \xF0\x9F\x90\x88.txt";

std::vector<RawFile> sample(bool links)
{
    std::vector<RawFile> files = {
        {"hello.txt", AE_IFREG, "Ala ma kota, kot ma Ale. Ala ma kota, kot ma Ale."},
        {"dir/", AE_IFDIR, "", "", 0755},
        {kPolish, AE_IFREG, std::string(300, 'x') + "end", "", 0600, 1'234'567'890},
        {"empty", AE_IFREG},
    };
    if (links)
        files.push_back({"dir/link", AE_IFLNK, "", "../hello.txt", 0777});
    return files;
}

// ---- tests ----

void testReading()
{
    for (const Raw kind : {Raw::Zip, Raw::StoredZip, Raw::Tar, Raw::TarGz, Raw::TarXz, Raw::SevenZip, Raw::StoredSevenZip}) {
        const Bytes whole = rawWrite(kind, sample(true));
        same(whole);
        const auto events = ourEvents(whole, true);
        assert(std::none_of(events.begin(), events.end(), [](const Event& e) { return e.code || !e.text.empty(); }));
        // Names and data come through, not only the same as in C (6).
        assert(std::any_of(events.begin(), events.end(), [](const Event& e) { return e.what.rfind(kPolish + "|", 0) == 0; }));
        assert(std::any_of(events.begin(), events.end(), [](const Event& e) { return e.what == "data " + std::string(300, 'x') + "end"; }));
        assert(std::any_of(events.begin(), events.end(), [](const Event& e) { return e.what.find("|../hello.txt|") != std::string::npos; }));

        for (std::size_t n = 0; n < whole.size(); ++n)
            same(Bytes(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(n)));
        for (std::size_t i = 0; i < whole.size(); ++i)
            for (const int damage : {0xFF, 0x01}) {
                Bytes bad = whole;
                bad[i] = static_cast<std::uint8_t>(bad[i] ^ damage);
                same(bad);
            }
    }
    same({});
    same(bytes("this is not an archive at all, but a sentence"));
    same(tar({}));
    same(tar({{"a", '0', "", "data"}, {"b", '1', "a"}, {"p", '6'}, {"d", '3'}}));
    same(tar({{"za\xBF\xF3\xB3\xE6", '0', "", "data"}, {"l", '2', "\xBF\xF3"}, {"after", '0', "", "x"}})); // Latin-2
    std::vector<TarEntry> many;
    for (int i = 0; i < 100; ++i)
        many.push_back({"n" + std::to_string(i), '0', "", std::string(static_cast<std::size_t>(i * 7), 'd')});
    same(tar(many));
}

void testChecksum() // (2)
{
    for (const Raw kind : {Raw::StoredSevenZip, Raw::StoredZip}) {
        Bytes bad = rawWrite(kind, {{"a.txt", AE_IFREG, "SOME DATA"}, {"b.txt", AE_IFREG, "more data"}});
        const std::string_view text = "SOME DATA";
        const auto at = std::search(bad.begin(), bad.end(), text.begin(), text.end());
        assert(at != bad.end());
        *at ^= 1;
        same(bad);
        auto r = la::Reader::fromMemory(bad);
        assert(r && *r->next());
        const auto data = r->readAll(100);
        assert(!data && data.error().code == (kind == Raw::StoredSevenZip ? la::errc::warn : la::errc::failed));
        assert(data.error().message.find("CRC") != std::string::npos);
        assert(!r->readAll(100));
        assert(*r->next() && la::asText(*r->readAll(100)) == "more data"); // the next one is fine
        const Sandbox box;
        assert(extract(bad, box.dest).error().message.find("a.txt: ") == 0);
    }
}

std::uint32_t crc32(const std::uint8_t* p, std::size_t n)
{
    std::uint32_t c = ~0u;
    for (; n > 0; --n) {
        c ^= *p++;
        for (int bit = 0; bit < 8; ++bit)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

// A 7z that asks for a dictionary over 1 GiB. C says "no memory" for ever; the loop that next() describes must end.
void testFatal()
{
    Bytes in = rawWrite(Raw::SevenZip, sample(false));
    const std::uint8_t coder[] = {0x23, 3, 1, 1, 5, 0x5D}; // LZMA with 5 bytes of properties, then the dictionary size
    const auto at = std::search(in.begin(), in.end(), std::begin(coder), std::end(coder));
    assert(in.end() - at > 10);
    at[9] = 0x41;
    const auto put = [&in](std::size_t to, std::uint32_t v) {
        for (std::size_t i = 0; i < 4; ++i)
            in[to + i] = static_cast<std::uint8_t>(v >> (8 * i));
    };
    const std::size_t header = 32 + in[12] + in[13] * 256u; // small enough for two bytes
    put(28, crc32(in.data() + header, in.size() - header));
    put(8, crc32(in.data() + 12, 20));
    auto r = la::Reader::fromMemory(in);
    assert(is(r->next().error(), std::errc::not_enough_memory));
    for (int again = 0; again < 2; ++again)
        assert(is(r->next().error(), la::errc::fatal) && is(r->readAll(1).error(), std::errc::invalid_argument));
    same(in);

    // The opposite: a damaged header in a tar is an error, and the entry after it can be read.
    in = tar({{"a", '0', "", "1"}, {"b", '0', "", ""}, {"c", '0', "", "3"}});
    in[1024] = 'x'; // the name of b, so its checksum is wrong
    r = la::Reader::fromMemory(in);
    assert((*r->next())->path == "a" && is(r->next().error(), la::errc::retry) && (*r->next())->path == "c");
    assert(la::asText(*r->readAll(1)) == "3" && !*r->next());
    same(in);
}

void testReadCalls()
{
    const Bytes in = rawWrite(Raw::Tar, {{"a", AE_IFREG, "0123456789"}, {"b", AE_IFREG, "b"}, {"c", AE_IFREG, ""}});
    std::uint8_t buf[4];
    auto r = la::Reader::fromMemory(in);
    assert(r);
    // before the first entry (4)
    assert(is(r->read(buf).error(), std::errc::invalid_argument));
    assert(is(r->readAll(100).error(), std::errc::invalid_argument));
    // the limit: known from the header, so more can be tried; and exactly the size is enough
    assert(*r->next());
    assert(is(r->readAll(0).error(), std::errc::file_too_large));
    assert(is(r->readAll(9).error(), std::errc::file_too_large));
    assert(la::asText(*r->readAll(10)) == "0123456789");
    // read twice
    assert(is(r->readAll(10).error(), std::errc::invalid_argument));
    assert(*r->read(buf) == 0 && *r->read(buf) == 0);
    // in pieces, then whole; the rest is skipped
    assert(*r->next() && *r->read(buf) == 1 && buf[0] == 'b');
    assert(is(r->readAll(10).error(), std::errc::invalid_argument));
    assert(*r->next() && r->readAll(0)->empty());
    assert(!*r->next() && !*r->next());
    assert(is(r->read(buf).error(), std::errc::invalid_argument));
    assert(is(r->readAll(1).error(), std::errc::invalid_argument));

    // The Reader owns the bytes, also after moves; an old one is closed properly when it is assigned to.
    auto one = la::Reader::fromMemory(Bytes(in));
    assert(one && *one->next());
    la::Reader two = std::move(*one);
    assert(is(one->next().error(), std::errc::invalid_argument) && is(one->read(buf).error(), std::errc::invalid_argument) &&
           is(one->readAll(1).error(), std::errc::invalid_argument) &&
           is(one->extract(temp / "never", kPlenty).error(), std::errc::invalid_argument));
    assert(!fs::exists(temp / "never"));
    assert(la::asText(*two.readAll(10)) == "0123456789");
    *r = std::move(two);
    assert((*r->next())->path == "b" && la::asText(*r->readAll(10)) == "b");

    // Text and bytes without a cast, and a size over the first buffer of readAll, at the limit and one over it.
    const std::string big(200'000, 'B');
    const Bytes zip = rawWrite(Raw::Zip, {{"big", AE_IFREG, big}});
    auto z = la::Reader::fromMemory(std::string(zip.begin(), zip.end()));
    assert(z && *z->next());
    assert(is(z->readAll(big.size() - 1).error(), std::errc::file_too_large));
    assert(la::asText(*z->readAll(big.size())) == big);
    const struct {
        char text[3], after[2];
    } noNul = {{'a', 'b', 'c'}, {'d', '\0'}};
    assert(la::Input(noNul.text).size() == 3); // not read past its end
    assert(la::Input("a\0b").size() == 3 && la::Input("").empty()); // only the NUL at the end is not data
    static_assert(!std::is_constructible_v<la::Input, const char*> && !std::is_constructible_v<la::Input, char*>);
    static_assert(!std::is_constructible_v<la::Input, char(&)[4]>);

    // orThrow
    try {
        la::orThrow(la::Reader::fromMemory("garbage"));
        assert(!"no exception");
    } catch (const std::system_error& e) {
        assert(e.code() == la::errc::fatal && std::strstr(e.what(), "Unrecognized archive format"));
    }
}

// A sparse file: a size of 1 GiB and one byte of data. Neither memory nor disk may be taken for it.
void testLimits()
{
    archive* a = archive_write_new();
    archive_write_set_format_pax_restricted(a);
    Bytes sparse;
    archive_write_open2(a, &sparse, nullptr, collect, nullptr, nullptr);
    archive_entry* e = archive_entry_new();
    archive_entry_set_pathname_utf8(e, "hole");
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_size(e, 1 << 30);
    archive_entry_sparse_add_entry(e, 0, 1);
    assert(archive_write_header(a, e) == ARCHIVE_OK && archive_write_data(a, "x", 1) == 1);
    archive_entry_free(e);
    assert(archive_write_free(a) == ARCHIVE_OK && sparse.size() < 100'000);
    auto r = la::Reader::fromMemory(sparse);
    const auto entry = r->next();
    assert(entry && *entry && (*entry)->size == std::uint64_t{1} << 30);
    failFrom = 1 << 20;
    assert(is(r->readAll(1 << 20).error(), std::errc::file_too_large));
    failFrom = 0;
    const Sandbox box;
    assert(is(extract(sparse, box.dest, {(1 << 30) - 1, 10}).error(), std::errc::file_too_large));
    assert(!fs::exists(box.dest / "hole"));

    const Bytes in = tar({{"a", '0', "", "12345"}, {"x/y/b", '0', "", "678"}, {"c/", '5'}});
    // a, x, x/y, x/y/b, c
    const auto all = extract(in, box.dest, {8, 5});
    assert(all && all->entries == 5 && all->bytes == 8 && all->warnings.empty());
    const Sandbox bytesOver, entriesOver, nothing;
    assert(is(extract(in, bytesOver.dest, {7, 5}).error(), std::errc::file_too_large));
    assert(readFile(bytesOver.dest / "a") == "12345" && !fs::exists(bytesOver.dest / "x" / "y" / "b"));
    assert(is(extract(in, entriesOver.dest, {8, 4}).error(), std::errc::file_too_large));
    assert(!fs::exists(entriesOver.dest / "c"));
    assert(is(extract(in, nothing.dest, {8, 0}).error(), std::errc::file_too_large) && fs::is_empty(nothing.dest));
    assert(extract(tar({}), nothing.dest, {0, 0})->entries == 0);
    // A size that is not known from the header: a zip written as a stream, without the end mark, which would lead to its list of files.
    a = archive_write_new();
    archive_write_set_format_zip(a);
    Bytes stream;
    archive_write_open2(a, &stream, nullptr, collect, nullptr, nullptr);
    e = archive_entry_new();
    archive_entry_update_pathname_utf8(e, "s");
    archive_entry_set_filetype(e, AE_IFREG);
    assert(archive_write_header(a, e) == ARCHIVE_OK && archive_write_data(a, "12345", 5) == 5);
    archive_entry_free(e);
    assert(archive_write_free(a) == ARCHIVE_OK);
    const std::string_view list = la::asText(stream).substr(0, la::asText(stream).find("PK\5\6"));
    for (const std::size_t max : {4, 5, 6}) {
        auto s = la::Reader::fromMemory(list);
        assert(!(*s->next())->size);
        const auto data = s->readAll(max);
        assert(max < 5 ? is(data.error(), std::errc::file_too_large) : la::asText(*data) == "12345");
        const Sandbox out;
        auto x = la::Reader::fromMemory(list);
        const auto done = x->extract(out.dest, {max, 1});
        assert(max < 5 ? is(done.error(), std::errc::file_too_large) : done->bytes == 5);
    }
    // A size of 0 in both headers of a file that is not empty: an error, not an empty file.
    Bytes zero = rawWrite(Raw::StoredZip, {{"z", AE_IFREG, "12345"}});
    for (const auto& [mark, at] : {std::pair("PK\3\4", 22), std::pair("PK\1\2", 24)})
        std::fill_n(zero.begin() + static_cast<std::ptrdiff_t>(la::asText(zero).find(mark)) + at, 4, std::uint8_t{0});
    auto z = la::Reader::fromMemory(zero);
    assert((*z->next())->size == std::uint64_t{0});
    assert(is(z->readAll(100).error(), la::errc::failed) && is(extract(zero, box.dest).error(), la::errc::failed));
    // Folders without an entry count too: one name can hold a thousand of them.
    std::string deep;
    for (int i = 0; i < 20; ++i)
        deep += "d/";
    const Bytes one = tar({{deep + "f", '0', "", ""}});
    assert(is(extract(one, nothing.dest, {0, 20}).error(), std::errc::file_too_large));
    assert(extract(one, nothing.dest, {0, 2})->entries == 2); // 19 of the folders are there now
}

void testHostileNames()
{
    const auto unsafe = la::errc::unsafe_path;
    const std::string unique = "/libarchive-cpp-test-" + std::to_string(std::random_device()());
    for (const std::string& name : {unique, "/" + unique, std::string("../up.txt"), std::string("a/../../up.txt"),
                                    std::string("a/../b.txt"), std::string("a/.."), std::string(".."),
                                    std::string("./../up.txt"), std::string("good.txt/../../outside/secret.txt"),
                                    std::string("../dest-evil/x"), std::string("../outside/secret.txt")})
        for (const char type : {'0', '5', '2', '1'})
            refuses({{name, type, type == '2' || type == '1' ? "good.txt" : ""}}, unsafe);
    assert(!fs::exists(unique));
    refuses({{"\xBF\xF3\xB3\xE6", '0', "", "x"}}, unsafe); // no name that could be checked

    // Real names on POSIX, but on Windows a drive, a stream, a device, another name, or no name at all.
    const std::string abs = (temp / "abs.txt").string();
    for (const std::string& name :
         {std::string("C:/x"), std::string("C:x"), std::string("C:"), std::string("c:\\x"), abs.substr(abs.find(':') + 1),
          std::string("\\\\localhost\\c$\\x"), std::string("\\\\?\\C:\\x"), std::string("\\\\.\\PhysicalDrive0"),
          std::string("..\\up.txt"), std::string("a\\..\\..\\up.txt"), std::string("a/..\\..\\up.txt"), std::string("a:b"),
          std::string("good.txt:stream"), std::string("good.txt::$DATA"), std::string("NUL"), std::string("nul.txt"),
          std::string("Con"), std::string("dir/AUX"), std::string("PRN/x"), std::string("com1"), std::string("COM9.log"),
          std::string("LPT1 .txt"), std::string("COM\xC2\xB9"), std::string("CONOUT$"), std::string("a."), std::string("a "),
          std::string("..."), std::string(".. /x"), std::string("dir./x"), std::string("a<b"), std::string("a|b"),
          std::string("a*"), std::string("a?"), std::string("a\"b"), std::string("tab\there")}) {
        if (la::detail::windows) {
            refuses({{name, '0', "", "x"}}, unsafe);
        } else if (name[0] != '/') {
            const Sandbox box;
            const auto r = extract(tar({{name, '0', "", "x"}}), box.dest);
            assert(r && r->bytes == 1 && readFile(box.dest / name) == "x");
            box.untouched();
        }
    }
    assert(!fs::exists(temp / "abs.txt"));
    // Close to a device name, but fine everywhere.
    for (const char* name : {"COM", "COM10", "com.txt", "NULL", "CONSOLE", "nul-", ".hidden", "..a", "a..b", "LPTx", "a~1"}) {
        const Sandbox box;
        assert(extract(tar({{name, '0', "", "x"}}), box.dest) && readFile(box.dest / name) == "x");
    }

    refuses({{"dev", '3'}}, std::errc::not_supported);
    refuses({{"pipe", '6'}}, std::errc::not_supported);
    // The folder itself: a folder entry is fine, anything else would replace it.
    for (const char* self : {".", "./", "././"}) {
        const Sandbox box;
        assert(extract(tar({{self, '5', "", "", 0}, {"./a", '0', "", "x"}}), box.dest) && readFile(box.dest / "a") == "x");
        for (const char type : {'2', '1'})
            refuses({{self, type, "good.txt"}}, unsafe);
    }
    // Files and folders in each other's way.
    refuses({{"good.txt/x", '0', "", "x"}}, std::errc::not_a_directory);
    refuses({{"d/", '5'}, {"d", '0', "", "x"}}, std::errc::is_a_directory);
    refuses({{"d/", '5'}, {"d", '2', "good.txt"}}, std::errc::is_a_directory); // C would put the link there
}

void testLinks()
{
    const auto unsafe = la::errc::unsafe_path;
    for (const std::string& target : {std::string("/etc/passwd"), std::string(".."), std::string("../outside"),
                                      std::string("../outside/secret.txt"), std::string("a/../.."), std::string("a/../b"),
                                      std::string("./../x")})
        for (const char type : {'1', '2'})
            refuses({{"link", type, target}}, unsafe);
    refuses({{"a/b/link", '2', "../../../x"}}, unsafe); // one level too many
    refuses({{"link", '1', "nothing.txt"}}, std::errc::no_such_file_or_directory);
    refuses({{"d/", '5'}, {"link", '1', "d"}}, unsafe);
    refuses({{"link", '1', "."}}, unsafe);
    if (la::detail::windows)
        for (const char* target : {"C:\\Windows", "C:x", "\\Windows", "\\\\localhost\\share", "..\\outside", "good.txt:s", "NUL"})
            for (const char type : {'1', '2'})
                refuses({{"link", type, target}}, unsafe);

    {
        const Sandbox box;
        const auto r = extract(tar({{"a.txt", '0', "", "text"}, {"sub/b.txt", '1', "a.txt"}}), box.dest);
        assert(r && r->bytes == 4 && readFile(box.dest / "sub" / "b.txt") == "text");
        assert(fs::hard_link_count(box.dest / "a.txt") == 2);
    }
    {
        // A hard link to itself, which GNU tar makes of "tar cf x.tar f f". C would remove f, and then find nothing to
        // link to. The same with a file that was there before, and with other letters where they mean the same file.
        const Sandbox box;
        writeFile(box.dest / "mine.txt", "mine");
        const auto r = extract(tar({{"f", '0', "", "data"}, {"f", '1', "f"}, {"mine.txt", '1', "./mine.txt"},
                                    {la::detail::windows ? "F" : "f", '1', "f"}, {"after", '0', "", "x"}}), box.dest);
        assert(r && r->entries == 5 && r->warnings.empty() && readFile(box.dest / "after") == "x");
        assert(readFile(box.dest / "f") == "data" && readFile(box.dest / "mine.txt") == "mine");
        // One that says it has no content, but has some: an error, not a success without it.
        const auto lie = extract(tar({{"pax", 'x', "", "21 SCHILY.realsize=0\n"}, {"f", '1', "f", "evil"}}), box.dest);
        assert(is(lie.error(), la::errc::failed) && readFile(box.dest / "f") == "data");
    }
    {
        // A file in the folder has another name outside of it. Neither a file of the same name nor a hard link with
        // content (pax has them, C writes into the target) changes that one.
        const Sandbox box;
        fs::create_hard_link(box.base / "outside" / "secret.txt", box.dest / "a.txt");
        const auto r = extract(tar({{"pax", 'x', "", "20 mtime=1000000000\n"}, {"b.txt", '1', "a.txt", "evil"}}), box.dest);
        assert(r && r->bytes == 4 && readFile(box.dest / "b.txt") == "evil" && readFile(box.dest / "a.txt") == "secret");
        assert(extract(tar({{"a.txt", '0', "", "evil"}}), box.dest) && readFile(box.dest / "a.txt") == "evil");
        box.untouched();
    }
    {
        // On macOS C would apply this one to x (AppleDouble) and delete it.
        const Sandbox box;
        assert(extract(tar({{"x", '0', "", "x"}, {"d/._x", '0', "", "text"}, {"._y", '0', "", ""}}), box.dest));
        assert(readFile(box.dest / "d" / "._x") == "text" && readFile(box.dest / "._y").empty());
    }

    // Links that are in the folder before.
    int kinds = 0;
    for (const bool junction : {false, true}) {
        const Sandbox box;
        const fs::path link = box.dest / "link";
#ifdef _WIN32
        const bool made = junction ? std::system(("mklink /J \"" + link.string() + "\" \"" + (box.base / "outside").string() + "\" >nul").c_str()) == 0
                                   : makeSymlink(box.base / "outside", link);
        assert(made || !junction); // every user can make a junction
#else
        const bool made = !junction && makeSymlink(box.base / "outside", link);
#endif
        if (!made)
            continue;
        ++kinds;
        assert(isLink(link));
        for (const TarEntry& e : {TarEntry{"link/new.txt", '0', "", "x"}, TarEntry{"link/secret.txt", '0', "", "x"},
                                  TarEntry{"./link//new.txt", '0', "", "x"}, TarEntry{"link/sub/new.txt", '0', "", "x"},
                                  TarEntry{"link/new/", '5'}, TarEntry{"link/", '5', "", "", 0700, 5}, TarEntry{"link", '5'},
                                  TarEntry{"link/l", '2', "x"}, TarEntry{"hard", '1', "link/secret.txt"},
                                  TarEntry{"hard", '1', "link"}, TarEntry{"link", '1', "../x"}}) {
            ++refused;
            assert(is(extract(tar({e}), box.dest).error(), unsafe));
            box.untouched();
            assert(isLink(link));
        }
        // An entry of the same name replaces the link, not what is behind it. The mode of a folder makes C keep a junction.
        assert(extract(tar({{"f", '0', "", "mine"}, {"link", '1', "f", "", 040755}}), box.dest));
        assert(!isLink(link) && readFile(link) == "mine");
        box.untouched();
        // The target folder itself may be reached through a link.
        const fs::path door = box.base / "door";
        const bool opened = junction ? false : makeSymlink(box.dest, door);
        if (opened) {
            const auto r = extract(tar({{"through.txt", '0', "", "x"}}), door);
            assert(r && readFile(box.dest / "through.txt") == "x");
            fs::remove(door);
        }
    }
    assert(kinds > 0);
#ifdef _WIN32
    {
        const Sandbox box; // a junction to nowhere is replaced too
        const fs::path link = box.dest / "link";
        assert(std::system(("mklink /J \"" + link.string() + "\" \"" + (box.base / "nowhere").string() + "\" >nul").c_str()) == 0);
        assert(extract(tar({{"link", '0', "", "mine"}}), box.dest) && !isLink(link) && readFile(link) == "mine");
        assert(!fs::exists(box.base / "nowhere"));
    }
#endif

    // Links from the archive; on Windows only with the right to make them.
    const Sandbox box;
    if (!makeSymlink(box.base / "outside", box.dest / "probe")) {
        std::puts("no right to create symbolic links: links from the archive are not tested");
        assert(!std::getenv("CI")); // there they must be
        const auto r = extract(tar({{"l", '2', "a.txt"}}), box.dest); // the error must come, not a missing link
        assert(!r && r.error().message.find("l: ") == 0);
        return;
    }
    fs::remove(box.dest / "probe");
    const Bytes good = tar({{"d/e/f.txt", '0', "", "text"}, {"d/up", '2', "../top.txt"}, {"top.txt", '0', "", "top"},
                            {"d/same", '2', "./e/f.txt"}, {"dangling", '2', "not/there"}});
    for (int again = 0; again < 2; ++again) { // also over what is there already
        assert(extract(good, box.dest));
        assert(isLink(box.dest / "d" / "up") && readFile(box.dest / "d" / "up") == "top");
        assert(readFile(box.dest / "d" / "same") == "text" && isLink(box.dest / "dangling"));
    }
    // A file over a dangling link must not create what the link points at.
    assert(extract(tar({{"dangling", '0', "", "x"}}), box.dest) && !isLink(box.dest / "dangling"));
    assert(!fs::exists(box.dest / "not"));
    refuses({{"d/", '5'}, {"l", '2', "d"}, {"l/x", '0', "", "x"}}, unsafe);
    refuses({{"d/", '5'}, {"l", '2', "d"}, {"l/", '5'}}, unsafe);
    refuses({{"d/", '5'}, {"l", '2', "."}, {"l/l/l/x", '0', "", "x"}}, unsafe);
    // The link is fine where it is, but under another name in a folder higher up it would point outside.
    refuses({{"a/b/l", '2', "../../good.txt"}, {"l", '1', "a/b/l"}}, unsafe);
    // d/l is the folder itself, so d/l/../x is outside, though it looks like d/x.
    refuses({{"d/l", '2', ".."}, {"m", '2', "d/l/../outside"}}, unsafe);
}

std::int64_t seconds(const fs::path& later, const fs::path& earlier)
{
    return std::chrono::duration_cast<std::chrono::seconds>(fs::last_write_time(later) - fs::last_write_time(earlier)).count();
}

void testExtract()
{
    const Sandbox box;
    const fs::path to = box.dest / "new" / "folder"; // made by extract
    for (const Raw kind : {Raw::Zip, Raw::Tar, Raw::TarGz, Raw::TarXz, Raw::SevenZip}) {
        const Bytes in = rawWrite(kind, sample(false));
        for (int again = 0; again < 2; ++again) { // over the same files
            const auto r = extract(in, to);
            assert(r && r->warnings.empty() && r->bytes == 49 + 303);
            assert(readFile(to / "hello.txt") == sample(false)[0].data);
            assert(readFile(to / la::detail::utf8Path(kPolish)) == std::string(300, 'x') + "end");
            assert(fs::is_directory(to / "dir") && fs::file_size(to / "empty") == 0);
            assert(seconds(to / la::detail::utf8Path(kPolish), to / "hello.txt") == 234'567'890);
            assert(seconds(to / "dir", to / "hello.txt") == 0); // set after the files were put in
        }
        fs::remove_all(to);
    }
    // An entry without a usable name stops it; one that has only some other fault is extracted, with a warning.
    assert(is(extract(tar({{"\xBF\xF3", '0', "", "x"}}), to).error(), la::errc::unsafe_path));
    const auto warned = extract(tar({{"pax", 'x', "", "13 mtime=abc\n"}, {"w", '0', "", "x"}, {"w2", '0', "", "x"}}), to);
    assert(warned && warned->bytes == 2 && warned->warnings.size() == 1 && warned->warnings[0].find("w: ") == 0);
    fs::remove_all(to);
    // Only what is left after next().
    auto r = la::Reader::fromMemory(tar({{"a", '0', "", "1"}, {"b", '0', "", "2"}}));
    assert(*r->next() && r->extract(to, kPlenty)->entries == 1 && !fs::exists(to / "a") && readFile(to / "b") == "2");
    assert(!*r->next());

    // A long path: over the 260 characters of Windows.
    const std::string dir(90, 'd');
    const std::string longName = dir + "/" + dir + "/" + dir + "/" + dir + "/file.txt";
    assert(extract(tar({{longName, '0', "", "deep"}}), box.dest / "long"));
#ifdef _WIN32
    const fs::path deep = L"\\\\?\\" + (fs::canonical(box.dest / "long") / longName).make_preferred().wstring();
#else
    const fs::path deep = box.dest / "long" / longName;
#endif
    assert(readFile(deep) == "deep");
#ifdef _WIN32
    // Not fs::remove_all: the one of MinGW never returns from a path this long.
    assert(std::system(("rmdir /s /q \"\\\\?\\" + fs::canonical(box.dest / "long").string() + "\"").c_str()) == 0);
#else
    // Permissions: cut by the umask, and without setuid.
    const mode_t old = umask(022);
    const auto p = extract(tar({{"suid", '0', "", "x", 06777}, {"ro", '0', "", "x", 0400}, {"rod/", '5', "", "", 0555},
                                {"rod/in", '0', "", "x"}}), box.dest / "perm");
    assert(p);
    umask(old);
    const auto mode = [&](const char* name) {
        struct stat st;
        assert(stat((box.dest / "perm" / name).c_str(), &st) == 0);
        return st.st_mode & 07777;
    };
    assert(mode("suid") == 0755 && mode("ro") == 0400 && mode("rod") == 0555);
    fs::permissions(box.dest / "perm" / "rod", fs::perms::owner_all);
    // A write to the disk that fails. C calls it a warning, and a file without a part of its data would look extracted.
    rlimit limit;
    assert(getrlimit(RLIMIT_FSIZE, &limit) == 0);
    const auto tooBig = [soft = limit.rlim_cur, &limit](bool on) {
        limit.rlim_cur = on ? 4096 : soft;
        assert(setrlimit(RLIMIT_FSIZE, &limit) == 0 && std::signal(SIGXFSZ, on ? SIG_IGN : SIG_DFL) != SIG_ERR);
    };
    const std::string big(10'000, 'x');
    archive* a = archive_write_disk_new();
    archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, (box.dest / "raw").c_str());
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    tooBig(true);
    const int header = archive_write_header(a, e);
    const auto written = archive_write_data_block(a, big.data(), big.size(), 0);
    const auto full = extract(tar({{"big", '0', "", big}}), box.dest);
    tooBig(false);
    archive_entry_free(e);
    archive_write_free(a);
    assert(header == ARCHIVE_OK && written == ARCHIVE_WARN);
    assert(!full && full.error().code.value() == EFBIG && full.error().message == "big: Write failed");
    // A name longer than the system takes: an error, and the current folder stays (libarchive could change it).
    const fs::path here = fs::current_path();
    std::string tooLong;
    for (int i = 0; i < 2100; ++i)
        tooLong += "d/";
    assert(!extract(tar({{tooLong + "f", '0', "", "x"}}), box.dest / "path", {10, 10'000}));
    assert(fs::current_path() == here);
#endif
    // A file in the place of the folder, and no name for it.
    writeFile(box.dest / "file", "x");
    assert(!extract(tar({}), box.dest / "file") && !extract(tar({}), fs::path()));

    // Cut archives: an error or the same files, never anything else.
    const Bytes in = rawWrite(Raw::Tar, sample(false));
    for (std::size_t n = 0; n < in.size(); n += 97)
        static_cast<void>(extract(Bytes(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(n)), box.dest / "cut"));
    assert(is(extract({}, box.dest).error(), la::errc::fatal));
    box.untouched();
}

void testNames()
{
    // Not UTF-8: a warning and no name, and the archive goes on.
    auto r = la::Reader::fromMemory(tar({{"\xBF\xF3\xB3\xE6", '0', "", "x"}, {"next", '0', "", "y"}}));
    auto e = r->next();
    assert(e && *e && (*e)->path.empty() && !(*e)->warning.empty() && la::asText(*r->readAll(1)) == "x");
    assert((*r->next())->path == "next");
    // A code page: "\x88" is l with stroke in CP852, the one of a Polish Windows. The names marked as UTF-8 stay.
    const Bytes old = tar({{"\x88.txt", '0', "", "x"}});
    auto cp = la::Reader::fromMemory(old, "CP852");
    if (la::detail::windows)
        assert(cp && (*cp->next())->path == "\xC5\x82.txt");
    else
        assert(!cp);
    assert(!la::Reader::fromMemory(old, "no-such-charset"));
    writeFile(temp / "old.tar", la::asText(old));
    {
        auto file = la::Reader::fromFile(temp / "old.tar", "CP852");
        assert(la::detail::windows ? (*file->next())->path == "\xC5\x82.txt" : !file);
    }
    fs::remove(temp / "old.tar");
    // Not UTF-8 in a pax record, which must be: always a warning; no name, or on Windows a guess.
    r = la::Reader::fromMemory(tar({{"pax", 'x', "", "12 path=a\xFF" "b\n"}, {"short", '0', "", "x"}}));
    e = r->next();
    assert(e && *e && !(*e)->warning.empty() && ((*e)->path.empty() || la::detail::windows));
#ifndef _WIN32
    // The locale of the thread is as before.
    assert(uselocale(locale_t{}) == LC_GLOBAL_LOCALE && std::strcmp(setlocale(LC_CTYPE, nullptr), "C") == 0);
#endif
}

void testWriting()
{
    const std::pair<Format, Raw> formats[] = {
        {Format::Zip, Raw::Zip}, {Format::Tar, Raw::Tar}, {Format::TarGz, Raw::TarGz}, {Format::SevenZip, Raw::SevenZip}};
    for (const auto& [format, raw] : formats) {
        const auto files = sample(true);
        // The same bytes as C, in memory and in a file.
        Bytes expected = rawWrite(raw, files);
        const fs::path path = temp / la::detail::utf8Path("\xC5\x82.bin");
        auto w = la::Writer::toMemory(format), f = la::Writer::toFile(path, format);
        assert(w && f);
        for (const RawFile& x : files) {
            const la::Entry entry{x.path, x.type == AE_IFDIR ? Type::Directory : x.type == AE_IFLNK ? Type::Symlink : Type::File,
                                  x.target, la::Time(std::chrono::seconds(x.mtime)), static_cast<unsigned>(x.perm)};
            errno = ENOMEM;
            assert(w->add(entry, x.data) && f->add(entry, x.data));
        }
        auto moved = std::move(*w);
        assert(is(w->add("x", "y").error(), std::errc::invalid_argument) && is(w->close().error(), std::errc::invalid_argument));
        Bytes got = *moved.close();
        assert(is(moved.close().error(), std::errc::invalid_argument) && is(moved.add("x", "y").error(), std::errc::invalid_argument));
        assert(f->close() && f->add("x", "y").error().code == std::errc::invalid_argument);
        std::string file = readFile(path);
        if (format == Format::TarGz) // the time of the compression
            for (std::size_t i = 4; i < 8; ++i)
                got[i] = expected[i] = 0, file[i] = 0;
        assert(got == expected && bytes(file) == expected);

        // Read back from the file.
        {
            auto r = la::Reader::fromFile(path);
            assert(r);
            std::size_t n = 0;
            while (auto e = la::orThrow(r->next()))
                n += e->warning.empty();
            assert(n == files.size());
        }

        // Bad entries are refused, and the archive is as if they had never been there.
        auto bad = la::Writer::toMemory(format);
        assert(bad->add("a", "1"));
        assert(is(bad->add("", "x").error(), std::errc::invalid_argument));
        assert(is(bad->add(std::string("a\0b", 3), "x").error(), std::errc::invalid_argument));
        assert(is(bad->add("\xBF\xF3", "x").error(), std::errc::invalid_argument));
        assert(is(bad->add({"d", Type::Directory}, "x").error(), std::errc::invalid_argument));
        assert(is(bad->add({"l", Type::Symlink}).error(), std::errc::invalid_argument));
        assert(is(bad->add({"l", Type::Symlink, "\xBF"}).error(), std::errc::invalid_argument));
        assert(is(bad->add({"l", Type::Symlink, std::string("a\0b", 3)}).error(), std::errc::invalid_argument));
        assert(is(bad->add({"o", Type::Other}).error(), std::errc::not_supported));
        // C would make a folder of these, and lose the content or the target.
        assert(is(bad->add("f/", "x").error(), std::errc::invalid_argument));
        assert(is(bad->add({"l/", Type::Symlink, "a"}).error(), std::errc::invalid_argument));
        if (la::detail::windows)
            assert(is(bad->add("f\\", "x").error(), std::errc::invalid_argument));
        // The first and the last time that the format can hold come back; C would store another one for those beyond.
        const std::int64_t farthest = std::numeric_limits<std::int64_t>::max(), earliest = std::numeric_limits<std::int64_t>::min();
        const auto [first, last] = format == Format::Zip        ? std::pair<std::int64_t, std::int64_t>(-315'619'200, 3'979'348'095)
                                   : format == Format::SevenZip ? std::pair<std::int64_t, std::int64_t>(-11'644'473'600, 1'833'029'933'770)
                                                                : std::pair(earliest, farthest);
        for (const std::int64_t t : {first, last}) {
            la::Entry timed{"t"};
            timed.time = la::Time(std::chrono::seconds(t));
            auto times = la::Writer::toMemory(format);
            assert(times->add(timed) && (*la::Reader::fromMemory(*times->close())->next())->time == timed.time);
            if (t == farthest || t == earliest)
                continue;
            timed.time = la::Time(std::chrono::seconds(t == first ? t - 1 : t + 1));
            assert(is(bad->add(timed, "x").error(), std::errc::invalid_argument));
        }
        const bool isTar = format == Format::Tar || format == Format::TarGz;
        assert(static_cast<bool>(bad->add({"h", Type::Hardlink, "a"})) == isTar);
        assert(bad->add("b", "2"));
        std::string names;
        auto back = la::Reader::fromMemory(*bad->close());
        while (auto e = la::orThrow(back->next()))
            names += e->path + (e->type == Type::Hardlink ? "=" + e->target : "") + " ";
        assert(names == (isTar ? "a h=a b " : "a b "));

        // An empty archive can be read back; the end is also written without close().
        assert(!*la::Reader::fromMemory(*la::Writer::toMemory(format)->close())->next());
        {
            auto open = la::Writer::toFile(path, format);
            assert(open->add("a", "1") && std::ifstream(path)); // others may open the file, as with fopen
        }
        auto again = la::Reader::fromFile(path);
        assert(*again->next() && la::asText(*again->readAll(1)) == "1" && !*again->next());
        *again = std::move(*back); // closes the file
        fs::remove(path);
    }

    // Defaults.
    auto w = la::Writer::toMemory(Format::Tar);
    assert(w->add("f", "x") && w->add({"d", Type::Directory}));
    auto r = la::Reader::fromMemory(*w->close());
    auto e = la::orThrow(r->next());
    assert(e->permissions == 0644u && e->time == la::Time() && e->size == std::uint64_t{1});
    e = la::orThrow(r->next());
    assert(e->permissions == 0755u && e->path == "d/");
}

void testFileErrors()
{
    // The errno of C.
    const fs::path missing = temp / "no" / "file.zip";
    archive* a = archive_read_new();
#ifdef _WIN32
    const int raw = archive_read_open_filename_w(a, missing.c_str(), 10240);
#else
    const int raw = archive_read_open_filename(a, missing.c_str(), 10240);
#endif
    const auto opened = la::Reader::fromFile(missing);
    assert(raw == ARCHIVE_FATAL && !opened && opened.error().code.value() == archive_errno(a) &&
           opened.error().message == archive_error_string(a));
    archive_read_free(a);
    assert(is(opened.error(), std::errc::no_such_file_or_directory));
    assert(is(la::Writer::toFile(missing, Format::Zip).error(), std::errc::no_such_file_or_directory));
    assert(!la::Reader::fromFile("") && !la::Writer::toFile("", Format::Zip)); // (8)
    assert(!la::Writer::toFile(temp, Format::Zip));

    // Out of memory while C writes: no exception passes through it, and the archive is not finished as if it was whole.
    std::string noise(300'000, ' ');
    std::minstd_rand random(1);
    for (char& c : noise)
        c = static_cast<char>(random() >> 8);
    for (const Format format : {Format::Tar, Format::TarGz}) {
        auto w = la::Writer::toMemory(format);
        failFrom = 100'000;
        const auto r = w->add("noise", noise);
        failFrom = 0;
        assert(is(r.error(), std::errc::not_enough_memory));
        assert(is(w->add("after", "x").error(), std::errc::not_enough_memory));
        assert(is(w->close().error(), std::errc::not_enough_memory));
    }

    // The writer of 7z cannot make its temporary file: the archive is not finished as if it was whole.
    const char* const tmp = la::detail::windows ? "TMP" : "TMPDIR";
    const char* const was = std::getenv(tmp);
    const std::string old = was ? was : "";
    auto seven = la::Writer::toMemory(Format::SevenZip);
    setVariable(tmp, missing.string());
    const auto noTemp = seven->add("noise", noise);
    setVariable(tmp, old);
    assert(!noTemp && !seven->close());

#ifdef __linux__
    // The disk is full, which shows up only when the file is closed (10).
    for (const Format format : {Format::Zip, Format::Tar, Format::TarGz, Format::SevenZip}) {
        auto full = la::Writer::toFile("/dev/full", format);
        assert(full && full->add("a", "small"));
        assert(is(full->close().error(), std::errc::no_space_on_device));
        auto big = la::Writer::toFile("/dev/full", format);
        const auto added = big->add("noise", noise);
        const auto closed = big->close();
        assert(!closed && (added || is(added.error(), std::errc::no_space_on_device)));
    }
#endif
}

} // namespace

int main()
{
#ifdef _MSC_VER // a failed assert goes to stderr and ends the program: no dialog that waits for a click
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    for (const int type : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        _CrtSetReportMode(type, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(type, _CRTDBG_FILE_STDERR);
    }
#endif
    temp = fs::canonical(fs::temp_directory_path()) / ("archive_test-" + std::to_string(std::random_device()()));
    assert(fs::create_directory(temp)); // new: nothing of anybody else is in it

    const std::pair<const char*, void (*)()> tests[] = {
        {"fatal", testFatal}, {"read calls", testReadCalls}, {"checksum", testChecksum}, {"names", testNames}, {"writing", testWriting},
        {"file errors", testFileErrors}, {"hostile names", testHostileNames}, {"links", testLinks}, {"limits", testLimits},
        {"extract", testExtract}, {"reading", testReading}};
    for (const auto& [name, test] : tests) {
        std::printf("%s\n", name);
        std::fflush(stdout); // the last one printed is the one that failed
        test();
    }

    fs::remove_all(temp);
    std::printf("ok: %d archives compared with C, %d errors among them, %d hostile archives refused\n", compared, errors, refused);
}
