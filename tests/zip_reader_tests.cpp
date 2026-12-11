// The add-on package reader (zip_reader.h): archives built here byte by byte, so each refusal is
// one field away from an archive that reads. Writes only under the harness's OMBRA_HOME.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/zip_reader.h"
#include "ombra/zip_writer.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

// 880 bytes ("Ombra add-on package. " x 40), raw deflate at level 9.
const std::string kDeflated("\xf3\xcf\x4d\x2a\x4a\x54\x48\x4c\x49\xd1\xcd\xcf\x53\x28\x48\x4c\xce\x4e\x4c\x4f\xd5"
                            "\x53\xf0\x1f\x15\x1d\x15\x1d\x15\xa5\x81\x28\x00",
                            33);
std::string Plain() {
    std::string s;
    for (int i = 0; i < 40; ++i) s += "Ombra add-on package. ";
    return s;
}

struct Item {
    std::string name;
    std::string data;            // as stored in the archive
    uint32_t    size     = 0;    // unpacked size
    uint32_t    crc      = 0;
    uint16_t    method   = 0;
    uint16_t    flags    = 0x0800;
    uint16_t    made_by  = 20;   // host 0 (DOS)
    uint32_t    attrs    = 0;
    std::string local_name;      // when it should differ from `name`
};

Item Stored(std::string name, std::string data) {
    Item i;
    i.name = std::move(name);
    i.size = static_cast<uint32_t>(data.size());
    i.crc  = Crc32(data.data(), data.size());
    i.data = std::move(data);
    return i;
}
Item Deflated(std::string name) {
    Item i;
    i.name   = std::move(name);
    const std::string plain = Plain();
    i.size   = static_cast<uint32_t>(plain.size());
    i.crc    = Crc32(plain.data(), plain.size());
    i.method = 8;
    i.data   = kDeflated;
    return i;
}

void Put16(std::string& s, uint32_t v) {
    s += static_cast<char>(v & 0xFF);
    s += static_cast<char>((v >> 8) & 0xFF);
}
void Put32(std::string& s, uint32_t v) {
    Put16(s, v & 0xFFFF);
    Put16(s, v >> 16);
}

std::string Build(const std::vector<Item>& items) {
    std::string           out, central;
    std::vector<uint32_t> offsets;
    for (const Item& i : items) {
        offsets.push_back(static_cast<uint32_t>(out.size()));
        const std::string& local = i.local_name.empty() ? i.name : i.local_name;
        Put32(out, 0x04034b50);
        Put16(out, 20);
        Put16(out, i.flags);
        Put16(out, i.method);
        Put32(out, 0);  // time, date
        Put32(out, i.crc);
        Put32(out, static_cast<uint32_t>(i.data.size()));
        Put32(out, i.size);
        Put16(out, static_cast<uint32_t>(local.size()));
        Put16(out, 0);
        out += local + i.data;
    }
    for (size_t k = 0; k < items.size(); ++k) {
        const Item& i = items[k];
        Put32(central, 0x02014b50);
        Put16(central, i.made_by);
        Put16(central, 20);
        Put16(central, i.flags);
        Put16(central, i.method);
        Put32(central, 0);
        Put32(central, i.crc);
        Put32(central, static_cast<uint32_t>(i.data.size()));
        Put32(central, i.size);
        Put16(central, static_cast<uint32_t>(i.name.size()));
        Put32(central, 0);  // extra, comment lengths
        Put32(central, 0);  // disk, internal attributes
        Put32(central, i.attrs);
        Put32(central, offsets[k]);
        central += i.name;
    }
    const uint32_t cd_at = static_cast<uint32_t>(out.size());
    out += central;
    Put32(out, 0x06054b50);
    Put32(out, 0);
    Put16(out, static_cast<uint32_t>(items.size()));
    Put16(out, static_cast<uint32_t>(items.size()));
    Put32(out, static_cast<uint32_t>(central.size()));
    Put32(out, cd_at);
    Put16(out, 0);
    return out;
}

// The error ReadZip gives, "" when it reads; the names it handed on in `names`.
std::string Read(const std::string& zip, std::vector<std::string>* names = nullptr, ZipLimits limits = {}) {
    std::string error;
    const bool  ok = ReadZip(zip, limits, [&](const ZipEntry& e, std::string_view) {
        if (names) names->push_back(e.dir ? e.name + "/" : e.name);
        return true;
    }, &error);
    CHECK(ok == error.empty());
    return error;
}

std::string Slurp(const fs::path& p) {
    std::ifstream     in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

TEST_CASE("zip reader: names Windows can't take safely are refused") {
    for (const char* ok : {"addon.json", "bin/tool.exe", "a b/c.d.txt", "ünïcode/файл.txt", ".hidden",
                           "com10", "lpt"})
        CHECK_MESSAGE(ZipNameIsSafe(ok), ok);
    for (const char* bad : {"", "/abs", "a//b", "a/", "../x", "a/../b", "./a", "a/.", "a\\b", "C:x", "a:stream",
                            "a<b", "a|b", "a?", "a*", "a\"b", "trail.", "trail ", "dir./x", "nul", "NUL.txt",
                            "Con", "con.d/x", "aux.json", "com1", "LPT9.dll", "conin$", "x/prn.txt"})
        CHECK_FALSE_MESSAGE(ZipNameIsSafe(bad), bad);
    CHECK_FALSE(ZipNameIsSafe(std::string("a\x01" "b")));
    CHECK_FALSE(ZipNameIsSafe(std::string("bad\xff.txt")));  // not UTF-8
    CHECK(ZipNameIsSafe(std::string(200, 'a')));
    CHECK_FALSE(ZipNameIsSafe(std::string(201, 'a')));
}

TEST_CASE("zip reader: stored and deflated entries unpack, folders made as names need them") {
    std::vector<Item> items = {Stored("addon.json", "{\"id\":\"x\"}"), Deflated("data/notes.txt"),
                               Stored("data/deep/", ""), Stored("empty.bin", "")};
    std::vector<std::string> names;
    CHECK(Read(Build(items), &names) == "");
    CHECK(names == std::vector<std::string>{"addon.json", "data/notes.txt", "data/deep/", "empty.bin"});

    const fs::path dest = fs::path(TestOutputPath(L"zip_reader\\unpack"));
    fs::create_directories(dest);
    std::string error;
    REQUIRE_MESSAGE(UnpackZip(Build(items), dest.wstring(), {}, &error), error);
    CHECK(Slurp(dest / "addon.json") == "{\"id\":\"x\"}");
    CHECK(Slurp(dest / "data" / "notes.txt") == Plain());
    CHECK(fs::is_directory(dest / "data" / "deep"));
    CHECK(fs::file_size(dest / "empty.bin") == 0);

    // ZipWriter's archives (stored, written for the diagnostics bundle) read back too.
    ZipWriter w;
    w.Add("logs/a.log", "line\n");
    w.Finish();
    names.clear();
    CHECK(Read(w.Bytes(), &names) == "");
    CHECK(names == std::vector<std::string>{"logs/a.log"});
}

TEST_CASE("zip reader: an unsafe or repeated name refuses the whole archive before anything is written") {
    const fs::path dest = fs::path(TestOutputPath(L"zip_reader\\unsafe"));
    fs::create_directories(dest);
    std::string error;
    CHECK_FALSE(UnpackZip(Build({Stored("fine.txt", "x"), Stored("../escape.txt", "x")}), dest.wstring(), {}, &error));
    CHECK(error == "the zip holds a file name Windows can't take safely: ../escape.txt");
    CHECK(fs::is_empty(dest));
    CHECK_FALSE(fs::exists(dest.parent_path() / "escape.txt"));

    CHECK(Read(Build({Stored("Tool.exe", "a"), Stored("tool.EXE", "b")})) == "the zip holds tool.EXE twice");
    CHECK(Read(Build({Stored("a", "file"), Stored("A/b.txt", "x")})) == "the zip holds a file where it needs a folder");
    CHECK(Read(Build({Stored("a/b.txt", "x"), Stored("A", "file")})) == "the zip holds A twice");
    CHECK(Read(Build({Stored("dir/", ""), Stored("DIR/", "")})) == "");  // one folder named twice is harmless
    Item cp437 = Stored("caf\x82.txt", "x");
    cp437.flags = 0;
    CHECK(Read(Build({cp437})) == "a file name in the zip isn't UTF-8");
    cp437.name = "plain.txt";
    CHECK(Read(Build({cp437})) == "");  // ASCII without the flag reads
}

TEST_CASE("zip reader: links, encryption, other methods and ZIP64 are refused") {
    Item link    = Stored("link", "target.txt");
    link.made_by = (3 << 8) | 20;
    link.attrs   = 0120777u << 16;
    CHECK(Read(Build({link})) == "the zip holds a link, link");
    link.attrs = 0100644u << 16;  // a regular Unix file
    CHECK(Read(Build({link})) == "");
    Item reparse  = Stored("junction", "");
    reparse.attrs = 0x400;
    CHECK(Read(Build({reparse})) == "the zip holds a link, junction");

    Item secret  = Stored("s.txt", "x");
    secret.flags = 0x0801;
    CHECK(Read(Build({secret})) == "encrypted zips aren't supported");
    Item bzip   = Stored("b.txt", "x");
    bzip.method = 12;
    CHECK(Read(Build({bzip})) == "the zip uses a compression method Ombra can't read");
    Item huge = Stored("h.txt", "x");
    huge.size = 0xFFFFFFFF;
    CHECK(Read(Build({huge})) == "ZIP64 archives aren't supported");
}

TEST_CASE("zip reader: sizes, checksums and headers must agree with the data") {
    Item crc = Stored("a.txt", "abc");
    crc.crc ^= 1;
    CHECK(Read(Build({crc})) == "the zip is damaged: a.txt doesn't match its checksum");
    Item short_size = Deflated("d.txt");
    short_size.size -= 1;
    CHECK(Read(Build({short_size})) == "the zip is damaged: d.txt doesn't unpack");
    Item long_size = Deflated("d.txt");
    long_size.size += 1;
    CHECK(Read(Build({long_size})) == "the zip is damaged: d.txt doesn't unpack");
    Item stored_mismatch = Stored("s.txt", "abc");
    stored_mismatch.size = 2;
    CHECK(Read(Build({stored_mismatch})) == "the zip is damaged");
    Item garbage = Deflated("g.txt");
    garbage.data = std::string("\xff\xff\xff\xff", 4);
    CHECK(Read(Build({garbage})) == "the zip is damaged: g.txt doesn't unpack");
    Item swapped       = Stored("shown.txt", "x");
    swapped.local_name = "other.txt";  // a reader trusting the local header would see another name
    CHECK(Read(Build({swapped})) == "the zip is damaged");
    Item dir_data = Stored("d/", "x");
    CHECK(Read(Build({dir_data})) == "the zip is damaged");

    const std::string good = Build({Stored("a.txt", "abc")});
    CHECK(Read(good.substr(0, good.size() - 1)) == "it isn't a zip file");
    CHECK(Read("PK") == "it isn't a zip file");
    CHECK(Read(std::string(100, '\0')) == "it isn't a zip file");
    std::string bad_offset = good;
    bad_offset[bad_offset.size() - 6] = 0x7f;  // the central directory's offset, past the end record
    CHECK(Read(bad_offset) == "the zip is damaged");
    std::string commented = good;
    commented[commented.size() - 2] = 3;  // a 3-byte comment after the end record
    CHECK(Read(commented + "hi!") == "");
    CHECK(Read(commented + "hi") == "it isn't a zip file");
}

TEST_CASE("zip reader: an archive over its limits is refused") {
    ZipLimits few;
    few.max_entries = 2;
    CHECK(Read(Build({Stored("a", "1"), Stored("b", "2"), Stored("c", "3")}), nullptr, few) == "the zip has too many files");
    ZipLimits small;
    small.max_total = 1 << 20;
    Item bomb = Deflated("bomb.bin");
    bomb.size = (1 << 20) + 1;  // declared past the limit: refused before inflating
    CHECK(Read(Build({bomb}), nullptr, small) == "the zip unpacks to more than 1 MB");
    const std::string two = Build({Deflated("one.txt"), Deflated("two.txt")});  // 1760 bytes in all
    CHECK(Read(two, nullptr, small) == "");
}

}  // namespace ombra::test
