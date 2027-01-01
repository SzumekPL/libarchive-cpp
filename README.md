<p align="center">
  <img width="700" src="docs/logo.svg" alt="libarchive-cpp: archives for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-0d9488?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/libarchive-3.8.12-fdba74?style=flat-square" alt="libarchive 3.8.12">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 24 lines in C, 6 with libarchive-cpp">

**The libarchive you know, without the pain of C.**

A small C++17/C++23 wrapper for [libarchive](https://www.libarchive.org/) 3.8.12, the C library for archives. It reads zip, 7z, tar, tar.gz and tar.xz, and writes zip, 7z, tar and tar.gz, in memory and in files.

- **Easy:** a loop over the entries, or one call to unpack everything.
- **Safe:** no entry can get out of the folder when you unpack, and sizes have a limit.
- **Clear:** errors are values (`std::expected`), or exceptions with `libarchive::orThrow`.
- **Small:** one header, C++17 or C++23, names always in UTF-8.
- **Tested:** 53608 reads compared with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(libarchive-cpp)
target_link_libraries(my_app PRIVATE archive_cpp::archive_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(archive_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE archive_cpp::archive_cpp)
```

The install puts the C headers, the libraries and the two C++17 headers in `archive_cpp` subfolders, so it does not overwrite the files of a system libarchive.

</details>

### Step 2. Use it

```cpp
#include <archive.hpp>
#include <iostream>

int main()
{
    // Writing to a file. Only close() says if the whole archive was written.
    auto w = libarchive::Writer::toFile("demo.zip", libarchive::Format::Zip);
    if (!w || !w->add("texts/cat.txt", "The cat sat.") || !w->add("texts/zażółć.txt", "gęślą jaźń") || !w->close()) {
        std::cerr << "could not write demo.zip\n";
        return 1;
    }

    // Unpacking a foreign archive: at most 100 MiB and 10 000 files, nothing outside the folder "demo".
    auto r = libarchive::Reader::fromFile("demo.zip");
    if (!r) {
        std::cerr << r.error().message << '\n';
        return 1;
    }
    const auto done = r->extract("demo", {100 << 20, 10'000});
    if (!done) {
        std::cerr << done.error().message << '\n';
        return 1;
    }
    std::cout << done->entries << " entries, " << done->bytes << " bytes\n";
}
```

Entry by entry, here with exceptions (`libarchive::orThrow` throws `std::system_error`):

```cpp
auto r = la::orThrow(la::Reader::fromMemory(bytes)); // namespace la = libarchive;
while (const auto entry = la::orThrow(r.next())) {
    std::cout << entry->path << ' ' << entry->size.value_or(0) << '\n';
    if (entry->type == la::Type::File) {
        const la::Bytes data = la::orThrow(r.readAll(1 << 20)); // at most 1 MiB, or you get file_too_large
        std::cout << la::asText(data) << '\n';
    }
}
```

## 📖 API

| Call | What it does |
|---|---|
| `Reader::fromFile(path, nameCharset = "UTF-8")` | Opens an archive from a file. It recognizes the format by the content. |
| `Reader::fromMemory(bytes, nameCharset = "UTF-8")` | Opens an archive from memory; it takes over `Bytes` given with `std::move`, and copies other data. |
| `Reader::next()` | The next entry (`std::optional<Entry>`), `nullopt` at the end. It skips by itself what you did not read. |
| `Reader::readAll(maxSize)` | The whole content of the current entry, at most `maxSize` bytes (the limit is required). |
| `Reader::read(buf)` | The next part of the content of the current entry; 0 is the end. |
| `Reader::extract(folder, {bytes, entries})` | Unpacks the remaining entries to a folder. Returns `Extracted{entries, bytes, warnings}`. |
| `Writer::toFile(path, format)`, `Writer::toMemory(format)` | Starts an archive: `Format::Zip`, `Tar`, `TarGz` or `SevenZip`. |
| `Writer::add(path, data)` | Adds a file with the permissions 0644 and without a time (it is read as 1970). |
| `Writer::add(entry, data = {})` | Adds a file, a folder or a link with the time and permissions from `Entry`. |
| `Writer::close()` | Ends the archive and closes the file. For `toMemory` it returns the ready bytes. |
| `Entry` | `path`, `type` (`File`, `Directory`, `Symlink`, `Hardlink`, `Other`), `target` (where the link leads), `time`, `permissions`, `size`, `warning`. |
| `Bytes`, `Result<T>`, `asText`, `orThrow` | `std::vector<std::uint8_t>`; `expected<T, Error>`; bytes as `std::string_view`; the value or `std::system_error`. |

<details>
<summary><b>Good to know: names, character sets, closing</b></summary>
<br>

- The input can be any `std::string`, `std::string_view`, string literal, or a `std::vector`, `std::array` or `span` of bytes, without a cast.
- `path` and `target` are `std::string` in UTF-8 on every system and with every locale. An `Entry::path` from a foreign archive can be anything, also `../../x`: `extract` checks it, and when you write to the disk yourself, you must do it.
- `nameCharset` says how to read names that the archive does not mark as UTF-8 (old zips, Windows Explorer): `"CP852"` for Polish Windows. It works only on Windows; elsewhere a value other than UTF-8 is an error.
- You can move `Reader` and `Writer`, but you cannot copy them. An object after a move, and a `Writer` after `close()`, return `std::errc::invalid_argument`.
- The destructor of `Writer` also ends the archive, but its error is lost, as in `std::ofstream`. Call `close()`.

</details>

## 🛡️ Unpacking foreign archives

`extract` refuses (`errc::unsafe_path`) and stops at an entry that has:

- an absolute path or one with `..`;
- on Windows also a name that is not a normal file there: `C:x`, `a:b`, `NUL`, `COM1.txt`, `a.`, `a<b` and so on;
- a symbolic link or a junction on the way, from the archive or already in the folder before;
- a symbolic link with an absolute path, leading outside the folder, or with `..` after another name;
- a hard link to something other than a normal file in this folder;
- a name that is not UTF-8, e.g. in a zip from Windows Explorer with Polish letters, opened without `"CP852"`.

Devices, pipes and sockets are `std::errc::not_supported`, going over the limit is `std::errc::file_too_large`. The limit of entries also counts folders that are created on the way. The limit of bytes counts the size of a file, so it also covers sparse files.

- Existing files are replaced, not overwritten in place: a file that has a second name (a hard link) outside the folder does not change there. For this reason a hard link with its own content (pax) becomes a separate file. What was unpacked before an error stays, also the file at which it stopped.
- The umask cuts the permissions. Setuid, the owner, ACL and extended attributes are not restored.
- Symbolic links on Windows need the right to create them (an administrator or the developer mode), or they are an error. Tar does not say if a link leads to a file or a folder, so libarchive usually creates a link to a file there.
- Nobody else can change the folder during this time: a link put there between the check and the write will be used.

## 🚨 Errors

`result.error()` is `Error { std::error_code code; std::string message; }`. When the system refused, `code` is an errno (`e.code == std::errc::no_such_file_or_directory`), in other cases the `ARCHIVE_*` result from C in the category `"libarchive"`. `message` is the text of the library itself (`archive_error_string`), in `extract` with the path of the entry before it.

| `libarchive::errc` | C code | When |
|---|---|---|
| `retry` | `ARCHIVE_RETRY` | =|| this entry cannot be read, the next one may be good |
| `warn` | = | writing: added, but not exactly as asked; reading: a wrong checksum in 7z |
| `failed` | = | the entry is damaged or not supported (e.g. encrypted), the next one may be good |
| `fatal` | = | nothing more can be done with this archive; this is not an archive |
| `unsafe_path` | none | `extract` refused an entry that could get out of the folder |

A warning is never lost. When an entry can be read, but something was wrong, the text is in `Entry::warning`, and in `extract` in the list `Extracted::warnings`. The exception is a name that is not UTF-8: `next()` then gives a warning and an empty path (on Windows from a pax record: one guessed in the code page of the system), and `extract` stops at an empty path. A warning for the data itself is an error, because it means that the data is wrong. After an error in `next()` or `read()` you can call `next()` again: it goes to the next entry, and if this is not possible, it returns `errc::fatal`.

## 🔍 Differences from the C API

The test compares the wrapper with raw C, mostly on bad data: 53608 reads, in which C reports 39629 errors. These are archives of seven kinds (zip, tar, tar.gz, tar.xz, 7z, zip and 7z without compression), cut in every place and with every byte damaged in two ways. Entries, data, codes and texts of errors must match. Separately, more than a hundred hostile archives try to get out of the folder. The differences are there on purpose:

<details>
<summary><b>Show all 10 differences</b></summary>
<br>

1. **An error while skipping the rest of an entry** comes alone. C reports it together with the next entry, which is then easy to lose.
2. **After an error in `read()`** the entry stays wrong until `next()`. In C the next call can give 0, so "the end, all is well". When it is not possible to read on, `next()` says `fatal`. C repeats the first error, e.g. "no memory", so a loop that waits for `fatal` would not end.
3. **The content of a symbolic link** is empty. From 7z C reads as many zeros as the target of the link has characters.
4. **`next()` after the end** gives the end again, and `read()` without an entry gives `invalid_argument`. In C both break the whole archive.
5. **An old `errno == ENOMEM`** does no harm. In C a name that cannot be converted then ends the program.
6. **Names are in UTF-8** also in the "C" locale, in which every program starts. In C on Linux there are `?` in place of Polish letters.
7. **`extract` guards the folder.** With all its security flags, C on Windows writes through a junction and takes `\abs` for a name inside the folder; on Linux it creates a hard link to a symbolic link. For a hard link with content it writes in place to its target, and for a link of a file to itself (`tar cf x.tar f f`) it deletes this file.
8. **An empty file name** is an error. C then reads the standard input.
9. **`Writer` rejects** names that are empty, have a NUL byte or are not UTF-8, hard links in zip and 7z, files and links with a name that ends with `/` (C makes folders without content from them), and a time that the format cannot hold: zip has the years 1960–2096, 7z starts in 1601 (C then writes another time).
10. **`Writer::close()` reports an error of closing the file** (e.g. a full disk). C ignores it, and after a failed write of a tar.gz it does not free the compressor (about 270 kB).

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer and a compiler with C++17 or newer. With FetchContent (git, the release tags in `CMakeLists.txt`), CMake downloads libarchive, zlib v1.4 and xz v5.8.5 and builds static libraries from them, without tools and tests. All other options of libarchive are off, so nothing from the system gets into it by accident. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

The first configuration on Windows takes a few minutes: libarchive checks more than a hundred features of the system.

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer libarchive release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow). It watches and updates the tags of zlib and xz in the same way.

</details>

## 🚧 Limits

- Not supported: reading a tree from the disk with ACL and attributes, encryption, your own data sources (callbacks) and other formats (ISO, cpio, rar, bzip2, zstd).
- `Writer::add` takes the whole file from memory, not in parts. While writing, 7z uses a temporary file.
- A tar cut exactly between entries looks complete: the format has nothing to tell the difference.
- The time is exact to a second.
- Without a UTF-8 locale in the system (`C.UTF-8` or `en_US.UTF-8`) Linux rejects names outside ASCII.
- On Windows `archive_entry.h` includes `<windows.h>`. Before it, `archive.hpp` defines `NOMINMAX` (if it is not defined).
- macOS was not checked.
- When there is no memory for the result, the vector throws `std::bad_alloc`.

## 📄 License

libarchive uses the New BSD license (file `COPYING` in its source), zlib the zlib license, and liblzma 0BSD. All three are linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
