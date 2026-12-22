// The add-on catalog (addon_catalog.h): parsing, choosing a version, its text, the package folder.
// The download runs in an ombra.exe child, outside these tests. Writes only under OMBRA_HOME.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/addon_catalog.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

const std::string kHash(64, 'a');

std::string Entry(const std::string& id, const std::string& version, const std::string& extra = {}, int api = 1) {
    return "{\"id\":\"" + id + "\",\"version\":\"" + version + "\",\"api\":" + std::to_string(api) +
           ",\"type\":\"addon\",\"url\":\"https://example.com/" + id + ".zip\",\"size\":1000,\"sha256\":\"" + kHash +
           "\"" + extra + "}";
}

std::string Catalog(const std::string& entries) { return "{\"catalog\":1,\"addons\":[" + entries + "]}"; }

std::optional<AddonCatalog> Parse(const std::string& text, std::string* error = nullptr) {
    std::string e;
    auto        c = ParseAddonCatalog(text, e);
    if (error) *error = e;
    return c;
}

}  // namespace

TEST_CASE("addon catalog: UTC timestamps") {
    CHECK(ParseUtcTimestamp("1970-01-01T00:00:00Z") == 0);
    CHECK(ParseUtcTimestamp("2026-12-20T12:00:00Z") == 1797768000);
    CHECK(ParseUtcTimestamp("2024-02-29T23:59:59Z") == 1709251199);
    CHECK_FALSE(ParseUtcTimestamp("2023-02-29T00:00:00Z"));
    CHECK_FALSE(ParseUtcTimestamp("2026-13-01T00:00:00Z"));
    CHECK_FALSE(ParseUtcTimestamp("2026-12-20T24:00:00Z"));
    CHECK_FALSE(ParseUtcTimestamp("2026-12-20 12:00:00Z"));
    CHECK_FALSE(ParseUtcTimestamp("2026-12-20T12:00:00"));
    CHECK_FALSE(ParseUtcTimestamp("2026-12-20T12:00:00.5Z"));
    CHECK_FALSE(ParseUtcTimestamp("1969-12-31T23:59:59Z"));
}

TEST_CASE("addon catalog: reads entries, leaves out bad ones") {
    const std::string extra =
        ",\"published\":\"2026-12-20T12:00:00Z\",\"group\":\"playing\",\"name\":\"Motion blur\",\"author\":\"Ombra\","
        "\"description\":\"Blends frames.\",\"l10n\":{\"pt-BR\":{\"name\":\"Desfoque\"}}";
    const auto c = Parse(Catalog(Entry("motion-blur", "1.0.0", extra) + "," +
                                 Entry("Bad Id", "1.0.0") + "," +
                                 Entry("x", "1.0") + "," +
                                 Entry("y", "1.0.0") + "," +
                                 "{\"id\":\"skin\",\"type\":\"skin\"}," +
                                 Entry("motion-blur", "1.0.0") + "," +
                                 Entry("z", "1.0.0", ",\"published\":\"yesterday\"")));
    REQUIRE(c);
    REQUIRE(c->entries.size() == 2);  // motion-blur and y
    const AddonCatalogEntry& e = c->entries[0];
    CHECK(e.id == "motion-blur");
    CHECK(e.version == AddonVersion{1, 0, 0});
    CHECK(e.api == 1);
    CHECK(e.size == 1000);
    CHECK(e.sha256 == kHash);
    CHECK(e.published_unix == *ParseUtcTimestamp("2026-12-20T12:00:00Z"));
    CHECK(e.group == "playing");
    CHECK(e.name == "Motion blur");
    CHECK(e.author == "Ombra");
    CHECK(e.l10n.at("pt-BR").name == "Desfoque");
    CHECK(c->entries[1].id == "y");
    // Bad id, bad version, a duplicate, a bad time; the skin is another Ombra's, silently.
    CHECK(c->warnings.size() == 4);
}

TEST_CASE("addon catalog: refuses what isn't a catalog") {
    std::string error;
    CHECK_FALSE(Parse("not json", &error));
    CHECK(error.find("isn't JSON") != std::string::npos);
    CHECK_FALSE(Parse("[]", &error));
    CHECK(error == "it isn't a catalog");
    CHECK_FALSE(Parse("{\"catalog\":2,\"addons\":[]}", &error));
    CHECK(error == "it needs a newer Ombra");
    CHECK_FALSE(Parse("{\"catalog\":1}", &error));
    CHECK(Parse(Catalog("")));
}

TEST_CASE("addon catalog: entry fields are checked") {
    const auto bad = [](const std::string& entry) {
        const auto c = Parse(Catalog(entry));
        return c && c->entries.empty() && c->warnings.size() == 1;
    };
    const std::string base = Entry("a", "1.0.0");
    CHECK(Parse(Catalog(base))->entries.size() == 1);
    const auto with = [&](const std::string& from, const std::string& to) {
        std::string e = base;
        e.replace(e.find(from), from.size(), to);
        return e;
    };
    CHECK(bad(with("\"size\":1000", "\"size\":0")));
    CHECK(bad(with("\"size\":1000", "\"size\":1.5")));
    CHECK(bad(with("\"size\":1000", "\"size\":999999999999")));
    CHECK(bad(with(kHash, kHash.substr(1))));
    CHECK(bad(with(kHash, std::string(63, 'a') + "g")));
    CHECK(bad(with("https://example.com/a.zip", "https://example.com/a b.zip")));
    CHECK(bad(with("https://example.com/a.zip", "https://example.com/a\\\".zip")));
    CHECK(bad(with("\"api\":1", "\"api\":0")));
    CHECK(bad(with("}", ",\"name\":\"\"}")));
    CHECK(bad(with("}", ",\"l10n\":{\"-x\":{}}}")));
    // A malformed group isn't worth hiding the add-on: it lists under More.
    const auto odd = Parse(Catalog(with("}", ",\"group\":\"Not A Group\"}")));
    REQUIRE(odd);
    REQUIRE(odd->entries.size() == 1);
    CHECK(odd->entries[0].group.empty());
    // Uppercase hex is taken, lowercased.
    std::string upper = kHash;
    for (char& ch : upper) ch = 'A';
    const auto c = Parse(Catalog(with(kHash, upper)));
    REQUIRE(c);
    REQUIRE(c->entries.size() == 1);
    CHECK(c->entries[0].sha256 == kHash);
}

TEST_CASE("addon catalog: the newest version this Ombra runs") {
    const auto c = Parse(Catalog(Entry("a", "1.2.0") + "," + Entry("a", "1.10.0") + "," + Entry("a", "2.0.0", "", 9) +
                                 "," + Entry("b", "0.1.0")));
    REQUIRE(c);
    const AddonCatalogEntry* a = NewestAddonEntry(*c, "a", {1, {0, 4, 0}});
    REQUIRE(a);
    CHECK(a->version == AddonVersion{1, 10, 0});
    CHECK(NewestAddonEntry(*c, "a", {9, {0, 4, 0}})->version == AddonVersion{2, 0, 0});
    CHECK_FALSE(NewestAddonEntry(*c, "c", {9, {0, 4, 0}}));

    const auto later = Parse(Catalog(Entry("a", "1.0.0") + "," + Entry("a", "1.1.0", ",\"min_ombra\":\"0.4.2\"") + "," +
                                     Entry("a", "1.2.0", ",\"min_ombra\":\"soon\"")));
    REQUIRE(later);
    CHECK(later->warnings.size() == 1);
    CHECK(NewestAddonEntry(*later, "a", {1, {0, 4, 1}})->version == AddonVersion{1, 0, 0});
    CHECK(NewestAddonEntry(*later, "a", {1, {0, 4, 2}})->version == AddonVersion{1, 1, 0});
}

TEST_CASE("addon catalog: a version for an API Ombra no longer speaks is never the newest, only what Browse explains") {
    const AddonPlatform platform{3, {0, 9, 0}, 2};  // speaks API 2 and 3
    const auto          c = Parse(Catalog(
        Entry("mixed", "1.0.0", "", 1) + "," + Entry("mixed", "1.1.0", "", 2) + "," + Entry("mixed", "1.2.0", "", 1) + "," +
        Entry("old", "1.0.0", "", 1) + "," + Entry("old", "1.1.0", "", 1) + "," +
        Entry("gap", "1.0.0", "", 1) + "," + Entry("gap", "3.0.0", "", 5) + "," + Entry("gap", "2.0.0", "", 4) + "," +
        Entry("soon", "1.1.0", ",\"min_ombra\":\"1.1.0\"", 3) + "," + Entry("soon", "1.0.0", ",\"min_ombra\":\"1.0.0\"", 3) + "," +
        Entry("tie", "1.0.0", "", 4) + "," + Entry("tie", "1.2.0", "", 4) + "," + Entry("tie", "1.1.0", "", 4)));
    REQUIRE(c);
    REQUIRE(c->entries.size() == 13);
    CHECK(NewestAddonEntry(*c, "mixed", platform)->version == AddonVersion{1, 1, 0});
    CHECK_FALSE(NewestAddonEntry(*c, "old", platform));

    const auto browse = [&](const char* id, AddonFit fit, AddonVersion version) {
        INFO(id);
        const AddonBrowseEntry b = BrowseAddonEntry(*c, id, platform);
        REQUIRE(b.entry);
        CHECK(b.fit == fit);
        CHECK(b.entry->version == version);
    };
    browse("mixed", AddonFit::kRuns, {1, 1, 0});
    browse("old", AddonFit::kOutdated, {1, 1, 0});
    browse("gap", AddonFit::kTooNew, {2, 0, 0});  // updating Ombra helps, so that is what it says
    browse("soon", AddonFit::kTooNew, {1, 0, 0});
    browse("tie", AddonFit::kTooNew, {1, 2, 0});
    CHECK_FALSE(BrowseAddonEntry(*c, "none", platform).entry);
}

TEST_CASE("addon catalog: text in Ombra's language") {
    AddonCatalogEntry e;
    e.name                = "Motion blur";
    e.description         = "Blends frames.";
    e.l10n["pt"]          = {"Desfoque", ""};
    e.l10n["pt-BR"]       = {"", "Mistura quadros."};
    const auto br         = LocalizedCatalogText(e, "pt-BR");
    CHECK(br.name == "Motion blur");  // pt-BR has no name; the base language isn't mixed in
    CHECK(br.description == "Mistura quadros.");
    CHECK(LocalizedCatalogText(e, "pt-PT").name == "Desfoque");
    CHECK(LocalizedCatalogText(e, "de").name == "Motion blur");
}

TEST_CASE("addon catalog: the add-on folder in an unpacked zip") {
    const fs::path root = fs::path(TestRoot()) / L"catalog-package";
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto touch = [](const fs::path& p) {
        fs::create_directories(p.parent_path());
        std::ofstream(p) << "{}";
    };
    std::string error;

    touch(root / L"flat" / L"addon.json");
    CHECK(AddonPackageFolder((root / L"flat").wstring(), error) == (root / L"flat").wstring());

    touch(root / L"nested" / L"motion-blur" / L"addon.json");
    CHECK(AddonPackageFolder((root / L"nested").wstring(), error) == (root / L"nested" / L"motion-blur").wstring());

    touch(root / L"two" / L"a" / L"addon.json");
    touch(root / L"two" / L"README.md");
    CHECK(AddonPackageFolder((root / L"two").wstring(), error).empty());
    CHECK(error.find("addon.json") != std::string::npos);

    touch(root / L"deep" / L"a" / L"b" / L"addon.json");
    CHECK(AddonPackageFolder((root / L"deep").wstring(), error).empty());
    fs::remove_all(root, ec);
}

}  // namespace ombra::test
