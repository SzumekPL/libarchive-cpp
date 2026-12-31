#pragma once
// C++17/C++23 RAII wrapper for libarchive 3.8.12: reads zip, 7z, tar, tar.gz and tar.xz, writes zip, 7z, tar and
// tar.gz, in memory or in a file, and extracts to a folder without letting an entry out of it. Names are UTF-8
// whatever the locale is. Errors carry the ARCHIVE_* result (libarchive::errc) or the errno as std::error_code.

#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX // archive_entry.h includes <windows.h>, whose min/max macros break std::min(a, b)
#endif
#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <share.h>
#else
#include <locale.h>
#endif

// Not `archive`: that is the name of the C struct.
namespace libarchive {

// Everything up to Bytes is shared by the C++17 and C++23 variants below: one category object, so error codes
// compare equal in a program that mixes both standards.

// The values of ARCHIVE_*: e.code == libarchive::errc::fatal. Reader::next() may be called after any of them.
enum class errc {
    retry = ARCHIVE_RETRY,   // reading: this entry is unreadable, the next one may be fine
    warn = ARCHIVE_WARN,     // writing: done, but not exactly as asked; reading: a file in a 7z fails its checksum
    failed = ARCHIVE_FAILED, // this entry is damaged or not supported, the next one may be fine
    fatal = ARCHIVE_FATAL,   // nothing more can be done with this archive
    unsafe_path = 1000,      // the wrapper's own: extract() refused an entry that could get out of the folder
};

} // namespace libarchive

template <>
struct std::is_error_code_enum<libarchive::errc> : std::true_type {};

namespace libarchive {

// name() "libarchive". The library has texts only for each single error (Error::message): message() is this table.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "libarchive"; }
        std::string message(int c) const override
        {
            switch (static_cast<errc>(c)) {
            case errc::retry: return "this entry is unreadable, the next one may be fine";
            case errc::warn: return "done, but not exactly as asked";
            case errc::failed: return "this entry is damaged or not supported";
            case errc::fatal: return "the archive is damaged or not supported";
            case errc::unsafe_path: return "the entry could be written outside the target folder";
            }
            return "unknown error";
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == libarchive::errc::failed, e.code == std::errc::no_space_on_device
    std::string message;  // libarchive's own text when it gives one, else code.message()
};

enum class Format {
    Zip,
    Tar, // pax: any length of names, any size
    TarGz,
    SevenZip,
};

enum class Type {
    File,
    Directory,
    Symlink,
    Hardlink, // another name of a file that came earlier in the archive (tar only)
    Other,    // a device, a pipe or a socket
};

using Time = std::chrono::time_point<std::chrono::system_clock, std::chrono::seconds>;

// One entry of an archive: what Reader::next() gives and Writer::add() takes.
struct Entry {
    std::string path; // UTF-8, with '/'. From a hostile archive it can be anything, "../../x" too: extract() checks it.
    Type type = Type::File;
    std::string target = {};                  // where a link points
    std::optional<Time> time = {};            // of the last change; whole seconds
    std::optional<unsigned> permissions = {}; // 0755; the writer's default is 0644 for a file and 0755 for a folder
    std::optional<std::uint64_t> size = {};   // the reader's: what the header says, if it does. The writer ignores it.
    // The reader's: libarchive read this entry, but not all of it was right, e.g. its name is not valid UTF-8: then
    // path is empty, or, for a pax record on Windows, a guess in the code page of the system. Empty: no warning. The
    // writer ignores it.
    std::string warning = {};
};

// For Reader::extract.
struct Limits {
    std::uint64_t bytes;   // the size of all files together
    std::uint64_t entries; // entries, and folders that have no entry of their own
};

// What Reader::extract did.
struct Extracted {
    std::uint64_t entries = 0;         // counted as in Limits
    std::uint64_t bytes = 0;           // counted as in Limits
    std::vector<std::string> warnings; // "path: text": extracted, but e.g. without the time
};

using Bytes = std::vector<std::uint8_t>;

} // namespace libarchive

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace libarchive { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace libarchive { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without the NUL at its end), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

// Bytes as text, without a copy: std::string s(asText(bytes)). Valid as long as the bytes.
inline std::string_view asText(span<const std::uint8_t> bytes) noexcept
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

namespace detail {

namespace fs = std::filesystem;

struct Free {
    void operator()(archive* a) const noexcept { archive_free(a); } // also closes; its result is lost
    void operator()(archive_entry* e) const noexcept { archive_entry_free(e); }
    void operator()(std::FILE* f) const noexcept { std::fclose(f); }
};
using Archive = std::unique_ptr<archive, Free>;
using EntryPtr = std::unique_ptr<archive_entry, Free>;

inline unexpected<Error> fail(std::error_code e) { return unexpected<Error>(Error{e, e.message()}); }
inline unexpected<Error> fail(std::error_code e, std::string why) { return unexpected<Error>(Error{e, std::move(why)}); }
inline unexpected<Error> fail(std::errc e, const char* why) { return fail(std::make_error_code(e), why); }
inline unexpected<Error> unsafe(const char* why) { return fail(errc::unsafe_path, why); }
inline unexpected<Error> movedFrom() { return fail(std::errc::invalid_argument, "the object is closed or was moved from"); }
inline unexpected<Error> noMemory() { return fail(std::make_error_code(std::errc::not_enough_memory)); }

// The last error of `a`, where a function returned r. The errno, when the system refused something (no such file, disk
// full); else r. libarchive's own numbers are not an errno: -1, EINVAL, and EFTYPE or EILSEQ for damaged data
// (archive_platform.h).
inline Error lastError(archive* a, int r)
{
    const int e = archive_errno(a);
    bool own = e <= 0 || e == EINVAL || e == EILSEQ;
#ifdef EFTYPE
    own = own || e == EFTYPE;
#endif
    const std::error_code code = own ? make_error_code(static_cast<errc>(r)) : std::error_code(e, std::generic_category());
    const char* text = archive_error_string(a);
    return {code, text ? text : code.message()};
}
inline unexpected<Error> fail(archive* a, int r) { return unexpected<Error>(lastError(a, r)); }

// On POSIX libarchive passes names through the charset of the locale: in "C", which every program starts with, all but
// ASCII turns into '?'. While this object lives, this thread has a UTF-8 locale. Without one on the system (glibc
// before 2.35 may have none) such names give a warning or an error. On Windows names go through UTF-16.
class Utf8Locale {
public:
#ifdef _WIN32
    Utf8Locale() noexcept {}
#else
    Utf8Locale() noexcept : old_(utf8() ? uselocale(utf8()) : locale_t{}) {}
    ~Utf8Locale()
    {
        if (old_)
            uselocale(old_);
    }
    Utf8Locale(const Utf8Locale&) = delete;
    Utf8Locale& operator=(const Utf8Locale&) = delete;

private:
    static locale_t utf8() noexcept
    {
        static const locale_t one = [] {
            const locale_t c = newlocale(LC_CTYPE_MASK, "C.UTF-8", locale_t{});
            return c ? c : newlocale(LC_CTYPE_MASK, "en_US.UTF-8", locale_t{});
        }();
        return one;
    }
    locale_t old_;
#endif
};

inline fs::path utf8Path(std::string_view s)
{
#ifdef __cpp_char8_t
    return fs::path(std::u8string(s.begin(), s.end())); // u8path is deprecated there
#else
    return fs::u8path(s.begin(), s.end());
#endif
}

#ifdef _WIN32
inline constexpr bool windows = true;
#else
inline constexpr bool windows = false;
#endif

// Can Windows have a file of this name? "a:b" is a stream of the file a, "a." and "a " are the file a, NUL is a device.
// libarchive would create most of them under the raw name, which other programs then cannot open or delete, and turn
// ':' into '_'.
inline bool fitsWindows(std::string_view part)
{
    for (const char c : part)
        if (static_cast<unsigned char>(c) < 32 || std::strchr("<>:\"|?*\\", c))
            return false;
    if (part.empty() || part.back() == '.' || part.back() == ' ')
        return false;
    std::string stem(part.substr(0, part.find('.'))); // NUL.txt is the device too
    while (!stem.empty() && stem.back() == ' ')
        stem.pop_back();
    for (char& c : stem)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    for (const char* device : {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"})
        if (stem == device)
            return false;
    if (stem.compare(0, 3, "COM") != 0 && stem.compare(0, 3, "LPT") != 0)
        return true;
    const std::string port = stem.substr(3); // a digit, also as a superscript
    return !(port.size() == 1 && port[0] >= '0' && port[0] <= '9') && port != "\xC2\xB9" && port != "\xC2\xB2" &&
           port != "\xC2\xB3";
}

// The parts of a name from an archive, without "." and empty ones. nullopt: it could lead out of the folder it belongs
// in. `up`: how many ".." it may start with, for the target of a symbolic link. No ".." after another part even there:
// that part may be a link itself, and then ".." does not lead back.
inline std::optional<std::vector<std::string_view>> parts(std::string_view name, std::size_t up = 0)
{
    const char* separators = windows ? "/\\" : "/";
    if (name.empty() || std::string_view(separators).find(name.front()) != std::string_view::npos)
        return std::nullopt;
    std::vector<std::string_view> all;
    while (!name.empty()) {
        const std::string_view part = name.substr(0, name.find_first_of(separators));
        name.remove_prefix(std::min<std::size_t>(part.size() + 1, name.size()));
        if (part.empty() || part == ".")
            continue;
        if (part == "..") {
            if (!all.empty() || up == 0)
                return std::nullopt;
            --up;
        } else if (windows && !fitsWindows(part)) {
            return std::nullopt;
        } else {
            all.push_back(part);
        }
    }
    return all;
}

enum class Found { Nothing, File, Folder, Link };

// What is at `p`, without following a link.
inline Result<Found> look(const fs::path& p)
{
#ifdef _WIN32
    // Not std::filesystem: in MinGW it knows no links. Any reparse point is a link here, so also a junction, through
    // which libarchive would write whatever its secure flags say (archive_write_disk_windows.c, file_information).
    const DWORD attributes = GetFileAttributesW(p.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            return Found::Nothing;
        return fail(std::error_code(static_cast<int>(e), std::system_category()));
    }
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return Found::Link;
    return attributes & FILE_ATTRIBUTE_DIRECTORY ? Found::Folder : Found::File;
#else
    std::error_code ec;
    switch (fs::symlink_status(p, ec).type()) {
    case fs::file_type::not_found: return Found::Nothing;
    case fs::file_type::none: return fail(ec);
    case fs::file_type::symlink: return Found::Link;
    case fs::file_type::directory: return Found::Folder;
    default: return Found::File;
    }
#endif
}

// Removes the link at `p`, not what it points at.
inline std::error_code removeLink(const fs::path& p)
{
    std::error_code ec;
#ifdef _WIN32
    if (!DeleteFileW(p.c_str()) && !RemoveDirectoryW(p.c_str())) // a link to a file, one to a folder
        ec.assign(static_cast<int>(GetLastError()), std::system_category());
#else
    fs::remove(p, ec);
#endif
    return ec;
}

// The folder with every link in its own path resolved: libarchive's check would refuse them.
inline Result<fs::path> openFolder(const fs::path& folder)
{
    std::error_code ec;
    if (!fs::is_directory(folder, ec))
        fs::create_directories(folder, ec);
    if (ec)
        return fail(ec);
    fs::path root = fs::canonical(folder, ec);
    if (ec)
        return fail(ec);
#ifdef _WIN32
    const std::wstring name = root.make_preferred().native();
    if (name.compare(0, 4, L"\\\\?\\") != 0) // lifts the limit of 260 characters
        root = (name.compare(0, 2, L"\\\\") == 0 ? L"\\\\?\\UNC" + name.substr(1) : L"\\\\?\\" + name);
#endif
    return root;
}

inline Bytes copy(Input data) { return Bytes(data.begin(), data.end()); }

} // namespace detail

// Goes through an archive, entry by entry; move-only. Zip, 7z, tar, tar.gz and tar.xz, recognised by their content.
// After a move from it every call gives std::errc::invalid_argument. One object must not be used from two threads at
// the same time.
class Reader {
public:
    // Errors: the errno of opening the file; errc::fatal: not an archive of a known format, or an empty one.
    // nameCharset: how to read names that the archive does not mark as UTF-8, which old zip programs, and Windows
    // Explorer, leave in the code page of their system: "CP852" for a Polish Windows. Windows only; elsewhere anything
    // but UTF-8 is an error here.
    static Result<Reader> fromFile(const std::filesystem::path& path, const std::string& nameCharset = "UTF-8")
    {
        if (path.empty()) // C would read standard input
            return detail::fail(std::make_error_code(std::errc::no_such_file_or_directory));
        return open({}, &path, nameCharset);
    }

    // Takes the bytes over from a temporary or a std::move(), else copies them.
    static Result<Reader> fromMemory(Bytes&& data, const std::string& nameCharset = "UTF-8")
    {
        return open(std::move(data), nullptr, nameCharset);
    }
    static Result<Reader> fromMemory(Input data, const std::string& nameCharset = "UTF-8")
    {
        return open(detail::copy(data), nullptr, nameCharset);
    }

    // The next entry, or nullopt at the end: while (auto e = orThrow(reader.next())). Skips what was not read of the
    // entry before it. After an error the following call goes on with the next entry if that is possible, and gives
    // errc::fatal if it is not.
    // Entry::warning tells what libarchive only warned about.
    // An archive cut off exactly between two entries of a tar looks like a whole one: tar has nothing to tell them apart.
    Result<std::optional<Entry>> next()
    {
        if (!s_)
            return detail::movedFrom();
        if (s_->at == At::End)
            return std::optional<Entry>();
        archive* a = s_->a.get();
        if (s_->at == At::Fatal) // C would repeat the first error, also when that is an errno
            return detail::fail(errc::fatal, detail::lastError(a, ARCHIVE_FATAL).message);
        const detail::Utf8Locale utf8;
        archive_entry* e = s_->e.get();
        errno = 0; // on a stale ENOMEM the functions that convert a name end the program
        if (std::exchange(s_->at, At::None) != At::None) {
            // C skips it inside archive_read_next_header, where an error hides the entry after it.
            if (const int r = archive_read_data_skip(a); r != ARCHIVE_OK)
                return detail::fail(a, r);
        }
        const int r = archive_read_next_header2(a, e);
        if (r == ARCHIVE_EOF) {
            s_->at = At::End;
            return std::optional<Entry>();
        }
        if (r == ARCHIVE_FATAL)
            s_->at = At::Fatal;
        if (r != ARCHIVE_OK && r != ARCHIVE_WARN) // ARCHIVE_RETRY is above ARCHIVE_WARN, and there is no entry
            return detail::fail(a, r);
        s_->at = At::Start;

        Entry entry;
        const auto text = [&](const char* (*get)(archive_entry*), std::string& to) {
            if (const char* s = get(e))
                to = s;
            else if (entry.warning.empty())
                entry.warning = "a name in the archive cannot be converted to UTF-8";
        };
        if (r == ARCHIVE_WARN)
            entry.warning = detail::lastError(a, r).message;
        text(archive_entry_pathname_utf8, entry.path);
        if (archive_entry_hardlink_is_set(e)) {
            entry.type = Type::Hardlink;
            text(archive_entry_hardlink_utf8, entry.target);
        } else if (const auto type = archive_entry_filetype(e); type == AE_IFLNK) {
            entry.type = Type::Symlink;
            text(archive_entry_symlink_utf8, entry.target);
        } else {
            entry.type = type == AE_IFREG ? Type::File : type == AE_IFDIR ? Type::Directory : Type::Other;
        }
        if (archive_entry_mtime_is_set(e))
            entry.time = Time(std::chrono::seconds(archive_entry_mtime(e)));
        if (archive_entry_perm_is_set(e))
            entry.permissions = static_cast<unsigned>(archive_entry_perm(e));
        if (archive_entry_size_is_set(e) && archive_entry_size(e) >= 0)
            entry.size = static_cast<std::uint64_t>(archive_entry_size(e));
        return entry;
    }

    // The whole content of the current entry, at most maxSize bytes: a small archive can hold a file of any size.
    // Errors: std::errc::file_too_large (over maxSize; known from the header it can be tried again with more),
    // errc::failed or warn (damaged, encrypted), errc::fatal; std::errc::invalid_argument when there is no current entry
    // or some of it was already read. Like any std::vector, the output can throw std::bad_alloc.
    Result<Bytes> readAll(std::size_t maxSize)
    {
        if (!s_)
            return detail::movedFrom();
        if (s_->at == At::Middle)
            return detail::fail(std::errc::invalid_argument, "the entry was already read");
        const auto tooLarge = [] { return detail::fail(std::errc::file_too_large, "the entry is larger than allowed"); };
        if (s_->at == At::Start && archive_entry_size_is_set(s_->e.get()) &&
            static_cast<std::uint64_t>(archive_entry_size(s_->e.get())) > maxSize)
            return tooLarge();
        Bytes out;
        const std::size_t most = std::min<std::size_t>(maxSize, out.max_size() - 1) + 1; // one more shows an overrun
        for (std::size_t used = 0;;) {
            if (used == out.size()) // never by the size in the header alone, which may be a lie
                out.resize(std::min<std::size_t>(most, std::max<std::size_t>(out.size() * 2, 65536)));
            const auto n = read(span<std::uint8_t>(out).subspan(used));
            if (!n)
                return unexpected<Error>(n.error());
            used += *n;
            if (used > maxSize)
                return tooLarge();
            if (*n == 0) {
                out.resize(used);
                return out;
            }
        }
    }

    // Reads the next piece of the current entry; gives the number of bytes, 0 at its end (or for an empty buffer).
    // Holes of a sparse file are read as zeros. A checksum is checked only at the end: until 0 comes, the data
    // may be damaged. After an error the rest of the entry cannot be read: every call gives an error until next().
    Result<std::size_t> read(span<std::uint8_t> out)
    {
        if (!s_)
            return detail::movedFrom();
        if (s_->at == At::Failed) // in C the call after an error may say 0: the end, all is well
            return detail::fail(errc::failed, "an earlier read of this entry failed");
        if (s_->at != At::Start && s_->at != At::Middle)
            return detail::fail(std::errc::invalid_argument, "there is no current entry");
        if (archive_entry_filetype(s_->e.get()) == AE_IFLNK) { // its target is in Entry; from a 7z C would read zeros
            s_->at = At::Middle;
            return std::size_t{0};
        }
        const detail::Utf8Locale utf8;
        const auto n = archive_read_data(s_->a.get(), out.data(), out.size());
        s_->at = n < 0 ? At::Failed : At::Middle;
        if (n < 0)
            return detail::fail(s_->a.get(), static_cast<int>(n));
        return static_cast<std::size_t>(n);
    }

    // Extracts all entries from the next one on into `folder`, which is created if needed. Nothing is ever written
    // outside of it. These entries are refused with errc::unsafe_path:
    //  - absolute names, names with "..", and names that are not valid UTF-8 (see nameCharset);
    //  - on Windows also names that are no plain file name there: C:x, a:b, NUL, "a.", ...;
    //  - entries that would be written through a link, or a junction, which is in the folder already or came from the
    //    archive;
    //  - symbolic links to an absolute path or out of the folder, or with ".." after another name;
    //  - hard links to something else than a file in the folder.
    // Devices, pipes and sockets give std::errc::not_supported, passing a limit std::errc::file_too_large.
    // A hard link with content of its own (pax) becomes a separate file.
    // Files that exist are replaced; permissions are cut by the umask, and setuid, owners, ACLs and extended attributes
    // are not restored. Symbolic links on Windows need the right to create them (administrator or developer mode).
    // The first error stops it: what was extracted by then stays, also the file it stopped in. Other entries that
    // libarchive only warns about are extracted and listed in `warnings`.
    // Nobody else may change the folder at the same time: a link put there between the check and the write is followed.
    Result<Extracted> extract(const std::filesystem::path& folder, Limits limits)
    {
        if (!s_)
            return detail::movedFrom();
        const auto root = detail::openFolder(folder);
        if (!root)
            return unexpected<Error>(root.error());
        const detail::Archive disk(archive_write_disk_new());
        if (!disk)
            return detail::noMemory();
        // The second line of defence behind extractOne. No _NOABSOLUTEPATHS: it would refuse the folder itself.
        archive_write_disk_set_options(disk.get(), ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                                                       ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_NO_AUTODIR);
        Extracted done;
        for (;;) {
            const auto entry = next();
            if (!entry)
                return unexpected<Error>(entry.error());
            if (!*entry)
                break;
            const std::string at = (*entry)->path + ": ";
            if (!(*entry)->warning.empty())
                done.warnings.push_back(at + (*entry)->warning);
            if (const auto r = extractOne(disk.get(), *root, **entry, limits, done); !r)
                return detail::fail(r.error().code, at + r.error().message);
        }
        // The times of the folders are set only now, after everything was put into them.
        if (const int r = archive_write_close(disk.get()); r != ARCHIVE_OK)
            return detail::fail(disk.get(), r);
        return done;
    }

private:
    // Where in the archive we are.
    enum class At {
        None,   // before the first entry, or after an error in next()
        Start,  // an entry, nothing of it read
        Middle, // some or all of it read
        Failed, // reading it failed
        Fatal,  // next() failed, and nothing more can be read
        End,
    };
    // On the heap: C points into data, so a move of the Reader must not move it, and it must outlive the handle.
    struct State {
        Bytes data;
        detail::Archive a;
        detail::EntryPtr e; // after a, so it is freed first: it refers to a
        At at = At::None;
    };
    explicit Reader(std::unique_ptr<State> s) noexcept : s_(std::move(s)) {}

    static Result<Reader> open(Bytes&& data, const std::filesystem::path* path, const std::string& nameCharset)
    {
        auto s = std::make_unique<State>();
        s->data = std::move(data);
        s->a.reset(archive_read_new());
        archive* a = s->a.get();
        if (!a)
            return detail::noMemory();
        s->e.reset(archive_entry_new2(a));
        if (!s->e)
            return detail::noMemory();
        const detail::Utf8Locale utf8;
        // Only these: other formats and filters are more code open to hostile data, and mtree reads files of the disk.
        for (const auto support : {archive_read_support_format_tar, archive_read_support_format_zip,
                                   archive_read_support_format_7zip, archive_read_support_filter_gzip,
                                   archive_read_support_filter_xz})
            if (const int r = support(a); r != ARCHIVE_OK)
                return detail::fail(a, r);
        // A 7z has no such option (its names are always Unicode), tar and zip have.
        if (const int r = archive_read_set_option(a, nullptr, "hdrcharset", nameCharset.c_str()); r != ARCHIVE_OK)
            return detail::fail(a, r);
#ifdef _WIN32
        const auto openFile = archive_read_open_filename_w;
#else
        const auto openFile = archive_read_open_filename;
#endif
        const int r = path ? openFile(a, path->c_str(), 65536) : archive_read_open_memory(a, s->data.data(), s->data.size());
        if (r != ARCHIVE_OK)
            return detail::fail(a, r);
        return Reader(std::move(s));
    }

    Result<void> extractOne(archive* disk, const std::filesystem::path& root, const Entry& entry, const Limits& limits,
                            Extracted& done)
    {
        using detail::Found;
        const auto count = [&]() -> Result<void> {
            if (done.entries == limits.entries)
                return detail::fail(std::errc::file_too_large, "more entries than allowed");
            ++done.entries;
            return {};
        };
        if (const auto r = count(); !r)
            return r;
        if (entry.path.empty())
            return detail::fail(errc::unsafe_path, "an entry without a usable name; " + entry.warning);
        const auto name = detail::parts(entry.path);
        if (!name)
            return detail::unsafe("the name leads out of the folder or is not valid on this system");
        if (entry.type == Type::Other)
            return detail::fail(std::errc::not_supported, "devices, pipes and sockets are not extracted");
        if (name->empty()) { // "./": the folder itself, as in a tar of "."
            if (entry.type == Type::Directory)
                return {};
            return detail::unsafe("the entry would replace the folder itself");
        }

        std::error_code ec;
        bool link = false; // there is one of this name
        bool same = false; // a hard link to itself
        std::filesystem::path to = root;
        for (std::size_t i = 0; i < name->size(); ++i) {
            to /= detail::utf8Path((*name)[i]);
            const auto found = detail::look(to);
            if (!found)
                return unexpected<Error>(found.error());
            const bool last = i + 1 == name->size();
            if (*found == Found::Link) {
                if (!last || entry.type == Type::Directory)
                    return detail::unsafe("the entry would be written through a link");
                link = true;
            } else if (last && *found == Found::Folder && entry.type != Type::Directory) {
                return detail::fail(std::errc::is_a_directory, "there is a folder of this name");
            } else if (!last && *found == Found::File) {
                return detail::fail(std::errc::not_a_directory, "a part of the path is a file");
            } else if (!last && *found == Found::Nothing) {
                if (const auto r = count(); !r)
                    return r;
                std::filesystem::create_directory(to, ec);
            }
            if (ec)
                return detail::fail(ec);
        }
        // The names from here on, not the ones that libarchive read: only these were checked.
        archive_entry* e = s_->e.get();
        const auto set = [e](auto call, const std::filesystem::path& p) { call(e, p.c_str()); };
#ifdef _WIN32
        set(archive_entry_copy_pathname_w, to);
        const auto setSymlink = archive_entry_copy_symlink_w;
        const auto setHardlink = archive_entry_copy_hardlink_w;
#else
        set(archive_entry_copy_pathname, to);
        const auto setSymlink = archive_entry_copy_symlink;
        const auto setHardlink = archive_entry_copy_hardlink;
#endif
        if (entry.type == Type::Symlink) {
            if (!detail::parts(entry.target, name->size() - 1))
                return detail::unsafe("the link points out of the folder");
            set(setSymlink, detail::utf8Path(entry.target));
        } else if (entry.type == Type::Hardlink) {
            const auto target = detail::parts(entry.target);
            if (!target)
                return detail::unsafe("the link points out of the folder");
            std::filesystem::path from = root;
            Found found = Found::Folder;
            for (const std::string_view part : *target) {
                from /= detail::utf8Path(part);
                const auto f = detail::look(from);
                if (!f)
                    return unexpected<Error>(f.error());
                found = *f;
                // Also the last part: a relative symbolic link points elsewhere under a name in another folder.
                if (found == Found::Link)
                    return detail::unsafe("the hard link leads through a symbolic link");
            }
            if (found == Found::Folder)
                return detail::unsafe("the hard link points to a folder");
            if (found == Found::Nothing)
                return detail::fail(std::errc::no_such_file_or_directory, "the target of the hard link does not exist");
            // Already a name of that file, or the file itself (tar cf x.tar f f). C would remove it before it links.
            std::error_code none;
            same = entry.size.value_or(0) == 0 && !link && std::filesystem::equivalent(from, to, none);
            // With content of its own it becomes a file of its own. C would write into the target, and so into every
            // other name of that file, also one outside the folder.
            if (entry.size.value_or(0) > 0)
                archive_entry_set_hardlink(e, nullptr);
            else
                set(setHardlink, from);
        }

#ifdef __APPLE__
        // C takes "._x" for the ACLs and attributes of x, whatever the flags are, but not without a size.
        if (name->back().substr(0, 2) == "._")
            archive_entry_unset_size(e);
#endif

        // By the size in the header first: a file made of holes takes no data, but has that size.
        const auto tooLarge = [] { return detail::fail(std::errc::file_too_large, "more data than allowed"); };
        const std::uint64_t left = limits.bytes - done.bytes;
        std::uint64_t size = entry.size.value_or(0);
        if (size > left)
            return tooLarge();
        const auto check = [&](int r) -> Result<void> { // of a call on disk
            if (r < ARCHIVE_WARN)
                return detail::fail(disk, r);
            if (r == ARCHIVE_WARN)
                done.warnings.push_back(entry.path + ": " + detail::lastError(disk, r).message);
            return {};
        };
        // Not left to C: it takes a junction for a folder, and could keep it and set the times of what is behind it.
        if (link && (ec = detail::removeLink(to)))
            return detail::fail(ec);
        if (const auto r = same ? Result<void>() : check(archive_write_header(disk, e)); !r)
            return r;
        if (entry.type == Type::File || entry.type == Type::Hardlink) { // also of size 0: the header may lie
            s_->at = At::Middle;
            for (;;) {
                const void* data = nullptr;
                std::size_t n = 0;
                la_int64_t offset = 0;
                const int r = archive_read_data_block(s_->a.get(), &data, &n, &offset);
                if (r == ARCHIVE_EOF)
                    break;
                if (r != ARCHIVE_OK)
                    return detail::fail(s_->a.get(), r);
                if (same)
                    return detail::fail(errc::failed, "a hard link to itself has content, but its header says it has none");
                if (offset < 0 || static_cast<std::uint64_t>(offset) > left || n > left - static_cast<std::uint64_t>(offset))
                    return tooLarge();
                size = std::max<std::uint64_t>(size, static_cast<std::uint64_t>(offset) + n);
                // A warning here is data that was not written.
                if (const auto w = archive_write_data_block(disk, data, n, offset); w < ARCHIVE_OK)
                    return detail::fail(disk, static_cast<int>(w));
            }
        }
        done.bytes += size;
        return check(archive_write_finish_entry(disk));
    }

    std::unique_ptr<State> s_;
};

// Writes an archive; move-only. Finish it with close(): only that tells whether all of it was written. The destructor
// does the same, but its errors are lost, like those of a std::ofstream. After close() or a move from it every call
// gives std::errc::invalid_argument. One object must not be used from two threads at the same time.
class Writer {
public:
    // An existing file is overwritten. Errors: the errno of opening the file.
    static Result<Writer> toFile(const std::filesystem::path& path, Format format)
    {
        // Not archive_write_open_filename: it ignores the result of closing the file, where a full disk may show up.
#ifdef _WIN32
        std::FILE* f = _wfsopen(path.c_str(), L"wb", _SH_DENYNO); // shared, as in C; _wfopen_s would lock it
#else
        std::FILE* f = std::fopen(path.c_str(), "wb");
#endif
        if (!f)
            return detail::fail(std::error_code(errno, std::generic_category()));
        return open(std::unique_ptr<std::FILE, detail::Free>(f), format);
    }

    // close() then gives the archive.
    static Result<Writer> toMemory(Format format) { return open(nullptr, format); }

    // Adds a file with its content, or a folder or a link (then without data). The size is that of the data.
    // Errors: std::errc::invalid_argument (an empty path or link target, one with a NUL or not in UTF-8, a '/' at the
    // end of something else than a folder, data for something else than a file, a time that the format cannot hold: a
    // zip has 1960 to 2096, a 7z starts in 1601), std::errc::not_supported (Type::Other; a hard link outside of tar):
    // nothing was added and the writer can go on. errc::warn: added, but not exactly as asked. Any other error can
    // leave half an entry in the archive, so it ends the writer: close() then fails too.
    Result<void> add(const Entry& entry, Input data = {})
    {
        if (!s_)
            return detail::movedFrom();
        const bool link = entry.type == Type::Symlink || entry.type == Type::Hardlink;
        if (entry.type == Type::Other || (entry.type == Type::Hardlink && !s_->tar)) // C would write an empty file
            return detail::fail(std::errc::not_supported, "the format cannot hold an entry of this type");
        if (entry.path.empty() || (link && entry.target.empty()))
            return detail::fail(std::errc::invalid_argument, "the entry has no name or the link no target");
        if (entry.path.find('\0') != std::string::npos || entry.target.find('\0') != std::string::npos)
            return detail::fail(std::errc::invalid_argument, "a name with a NUL"); // C would cut it there
        if (entry.type != Type::File && !data.empty())
            return detail::fail(std::errc::invalid_argument, "only a file has data");
        const char end = entry.path.back(); // C would make a folder of it, without the data or the target
        if (entry.type != Type::Directory && (end == '/' || (detail::windows && end == '\\')))
            return detail::fail(std::errc::invalid_argument, "only the name of a folder ends with a slash");
        const std::int64_t time = entry.time.value_or(Time()).time_since_epoch().count();
        if (time < s_->firstTime || time > s_->lastTime)
            return detail::fail(std::errc::invalid_argument, "the format cannot hold this time"); // C stores another one

        const detail::Utf8Locale utf8;
        archive* a = s_->a.get();
        const detail::EntryPtr owner(archive_entry_new2(a));
        archive_entry* e = owner.get();
        if (!e)
            return detail::noMemory();
        errno = 0; // on a stale ENOMEM the functions that convert a name end the program
        // Asking for the wide form checks the name, and on Windows the writers need it: from UTF-8 alone they go through
        // the locale and lose all but ASCII.
        archive_entry_set_pathname_utf8(e, entry.path.c_str());
        bool converted = archive_entry_pathname_w(e) != nullptr;
        if (entry.type == Type::Symlink) {
            archive_entry_set_symlink_utf8(e, entry.target.c_str());
            converted = converted && archive_entry_symlink_w(e);
        } else if (entry.type == Type::Hardlink) {
            archive_entry_set_hardlink_utf8(e, entry.target.c_str());
            converted = converted && archive_entry_hardlink_w(e);
        }
        if (!converted) // C would write the raw bytes and only warn
            return detail::fail(std::errc::invalid_argument, "a name is not valid UTF-8");
        const bool folder = entry.type == Type::Directory;
        archive_entry_set_filetype(e, folder ? AE_IFDIR : entry.type == Type::Symlink ? AE_IFLNK : AE_IFREG);
        archive_entry_set_perm(e, static_cast<__LA_MODE_T>(entry.permissions.value_or(folder ? 0755 : 0644) & 07777));
        archive_entry_set_mtime(e, static_cast<time_t>(time), 0);
        archive_entry_set_size(e, static_cast<la_int64_t>(data.size()));

        std::optional<Error> warning;
        const auto check = [&](la_ssize_t r) -> Result<void> {
            if (s_->error != 0)
                return detail::fail(std::error_code(s_->error, std::generic_category()));
            if (r < ARCHIVE_WARN) {
                s_->error = EIO; // half of the entry may be in the archive: never close it as if it were whole
                return detail::fail(a, static_cast<int>(r));
            }
            if (r < ARCHIVE_OK && !warning) {
                s_->error = EIO; // stays if the copy of the text throws: the entry is not finished then
                warning = Error{errc::warn, detail::lastError(a, static_cast<int>(r)).message};
                s_->error = 0;
            }
            return {};
        };
        if (const auto r = check(archive_write_header(a, e)); !r)
            return r;
        while (!data.empty()) {
            const la_ssize_t n = archive_write_data(a, data.data(), data.size()); // at most INT_MAX at once
            if (const auto r = check(n); !r)
                return r;
            if (n <= 0)
                return check(ARCHIVE_FATAL); // it takes no more, though it was told the size
            data = data.subspan(static_cast<std::size_t>(n));
        }
        if (const auto r = check(archive_write_finish_entry(a)); !r)
            return r;
        if (warning)
            return unexpected<Error>(*warning);
        return {};
    }

    // A file with the default permissions and no time (it reads back as 1970).
    Result<void> add(const std::string& path, Input data)
    {
        Entry entry;
        entry.path = path;
        return add(entry, data);
    }

    // Finishes the archive and closes the file; the object is closed after it, whatever it returns. Gives the archive
    // for toMemory, and nothing for toFile.
    Result<Bytes> close()
    {
        const std::unique_ptr<State> s = std::move(s_);
        if (!s)
            return detail::movedFrom();
        const detail::Utf8Locale utf8;
        const int r = archive_write_close(s->a.get());
        if (s->error != 0)
            return detail::fail(std::error_code(s->error, std::generic_category()));
        if (r != ARCHIVE_OK)
            return detail::fail(s->a.get(), r);
        errno = 0;
        if (s->file && std::fclose(s->file.release()) != 0)
            return detail::fail(std::error_code(errno, std::generic_category()));
        return std::move(s->memory);
    }

private:
    // On the heap: C keeps a pointer to it for write().
    struct State {
        Bytes memory;
        std::unique_ptr<std::FILE, detail::Free> file; // none: into memory
        bool tar = false;
        std::int64_t firstTime = (std::numeric_limits<std::int64_t>::min)(); // what comes back as it was
        std::int64_t lastTime = (std::numeric_limits<std::int64_t>::max)();
        int error = 0; // the errno of the first failed write; nothing is written after it
        detail::Archive a; // last: freeing it can still write
    };
    explicit Writer(std::unique_ptr<State> s) noexcept : s_(std::move(s)) {}

    // C is not told about a failure, add() and close() report it: C would leave its gzip compressor open, and leak it.
    static la_ssize_t write(archive*, void* state, const void* data, std::size_t size) noexcept
    {
        State& s = *static_cast<State*>(state);
        if (s.error == 0 && s.file) {
            errno = 0;
            if (std::fwrite(data, 1, size, s.file.get()) != size)
                s.error = errno != 0 ? errno : EIO;
        } else if (s.error == 0) {
            try { // no exception may pass through C
                const auto* p = static_cast<const std::uint8_t*>(data);
                s.memory.insert(s.memory.end(), p, p + size);
            } catch (const std::exception&) { // bad_alloc, or length_error
                s.error = ENOMEM;
            }
        }
        return static_cast<la_ssize_t>(size);
    }

    static Result<Writer> open(std::unique_ptr<std::FILE, detail::Free> file, Format format)
    {
        auto s = std::make_unique<State>();
        s->file = std::move(file);
        s->tar = format == Format::Tar || format == Format::TarGz;
        if (format == Format::Zip) { // 32 bits, which libarchive reads as 1960 to 2096 (to_time_t)
            s->firstTime = -315'619'200;
            s->lastTime = 3'979'348'095;
        } else if (format == Format::SevenZip) { // 64 bits of 100 ns since 1601
            s->firstTime = -11'644'473'600;
            s->lastTime = 1'833'029'933'770;
        }
        s->a.reset(archive_write_new());
        archive* a = s->a.get();
        if (!a)
            return detail::noMemory();
        const detail::Utf8Locale utf8;
        int r = format == Format::Zip        ? archive_write_set_format_zip(a)
                : format == Format::SevenZip ? archive_write_set_format_7zip(a)
                                             : archive_write_set_format_pax_restricted(a);
        if (r == ARCHIVE_OK && format == Format::TarGz)
            r = archive_write_add_filter_gzip(a);
        if (r == ARCHIVE_OK && format == Format::Zip) // else C writes the names in the charset of the locale
            r = archive_write_set_format_option(a, nullptr, "hdrcharset", "UTF-8");
        if (r == ARCHIVE_OK)
            r = archive_write_set_bytes_in_last_block(a, 1); // no padding after the end
        if (r == ARCHIVE_OK)
            r = archive_write_open2(a, s.get(), nullptr, write, nullptr, nullptr);
        if (r != ARCHIVE_OK)
            return detail::fail(a, r);
        return Writer(std::move(s));
    }

    std::unique_ptr<State> s_;
};

}} // namespace libarchive::cxx23 or libarchive::cxx17
