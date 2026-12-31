#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break archive.hpp
#endif
#include <archive.hpp>

int main()
{
    // One format per library behind it: zlib and liblzma are linked too.
    for (const auto format : {libarchive::Format::TarGz, libarchive::Format::SevenZip}) {
        auto w = libarchive::Writer::toMemory(format);
        if (!w || !w->add("dir/hello.txt", "hello"))
            return 1;
        const auto archive = w->close();
        if (!archive)
            return 1;
        auto r = libarchive::Reader::fromMemory(*archive);
        const auto entry = r ? r->next() : libarchive::Result<std::optional<libarchive::Entry>>();
        if (!entry || !*entry || (*entry)->path != "dir/hello.txt")
            return 1;
        const auto data = r->readAll(100);
        if (!data || libarchive::asText(*data) != "hello")
            return 1;
    }
    return 0;
}
