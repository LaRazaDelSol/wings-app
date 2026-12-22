// Wings TV app - Link names, multipart sets, game grouping, Best and facets.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The parser is checked against the 75 test vectors of
// docs/research/links-grouping.md (expected values = the reference parser's
// output) and against the whole
// recorded catalogue (recon/samples/library.json: 35,559 links), whose numbers
// must equal the research's. The C++ port was also diffed field by field
// against the reference over every link, set, title and game
// (tests/tools/links_dump.cpp: 0 differences).

#include "orbit/game_group.hpp"
#include "orbit/game_page.hpp"
#include "orbit/link_facets.hpp"
#include "orbit/link_meta.hpp"
#include "orbit/link_sets.hpp"
#include "orbit/pegasus_backend.hpp"
#include "orbit/ranking.hpp"
#include "wings/replay_transport.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>

namespace orbit
{
namespace
{

// ---- the research's 75 vectors ----

struct Vector
{
    const char *name;
    const char *url_host;
    const char *region;
    const char *lang_from;
    const char *lang_to;
    const char *fw;
    bool fw_plus;
    bool backport;
    const char *backport_target;
    LinkKind kind;
    bool kind_inferred;
    bool all_dlc;
    LinkFormat format;
    bool standard;
    const char *version;
    int release;
    int part;
    bool part_unknown;
    bool truncated;
    const char *tags;
    const char *packager;
    const char *host;
    HostSource host_from;
    const char *size_text;
    const char *title_id;
    const char *label;
};

const Vector kVectors[] = {
    {"USA 12.xx Base - Vikingfile part 5", "vikingfile.com", "USA", "", "", "12.xx", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, 5, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"EUR 9.xx Base - Akirabox", "akirabox.com", "EUR", "", "", "9.xx", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"JPN 11.xx Base - Rootz part 3", "rootz.so", "JPN", "", "", "11.xx", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, 3, false, false, "", "", "Rootz", HostSource::url, "", "", ""},
    {"ASIA 9.xx Base - Akirabox part 2", "akirabox.com", "ASIA", "", "", "9.xx", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, 2, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"HK 10.xx Base - Rootz", "rootz.so", "HK", "", "", "10.xx", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Rootz", HostSource::url, "", "", ""},
    {"EUR 5.00 Base - Mega", "mega.nz", "EUR", "", "", "5.00", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Mega", HostSource::url, "", "", ""},
    {"EUR 7.61 Base - 1fichier part 1", "1fichier.com", "EUR", "", "", "7.61", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, 1, false, false, "", "", "1fichier", HostSource::url, "", "", ""},
    {"USA 13.60 Game (v01.010.000) (All DLC) - Vikingfile part 1", "vikingfile.com", "USA", "", "", "13.60", false, false, "", LinkKind::game_dlc, false, true, LinkFormat::none, false, "01.010.000", -1, 1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"EUR 6.xx BackPort 4.xx - Vikingfile", "vikingfile.com", "EUR", "", "", "6.xx", false, true, "4.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"USA 7.xx BackPort 4.xx - 1fichier part 3", "1fichier.com", "USA", "", "", "7.xx", false, true, "4.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, 3, false, false, "", "", "1fichier", HostSource::url, "", "", ""},
    {"USA 12.40 BackPort 4.xx - Rootz", "rootz.so", "USA", "", "", "12.40", false, true, "4.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Rootz", HostSource::url, "", "", ""},
    {"EUR 9.xx BackPort 7.xx - Gofile", "gofile.io", "EUR", "", "", "9.xx", false, true, "7.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Gofile", HostSource::url, "", "", ""},
    {"EUR BackPort 4.xx - Vikingfile", "vikingfile.com", "EUR", "", "", "", false, true, "4.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"USA 11.xx BackPort - Akirabox", "akirabox.com", "USA", "", "", "11.xx", false, true, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"EUR 11.xx BackPort - Vikingfile part 1", "vikingfile.com", "EUR", "", "", "11.xx", false, true, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, 1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"EUR exFAT 01.000 Base - VIKI (exFAT)", "pippo26442999.github.io", "EUR", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, false, "01.000", -1, -1, false, false, "", "", "VikingFile", HostSource::name, "", "", ""},
    {"USA exFAT 01.006 Base - FileK (exFAT)", "pippo26442999.github.io", "USA", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, false, "01.006", -1, -1, false, false, "", "", "FileKeeper", HostSource::name, "", "", ""},
    {"JPN exFAT 01.060 Base - Vault (exFAT)", "pippo26442999.github.io", "JPN", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, false, "01.060", -1, -1, false, false, "", "", "DataVaults", HostSource::name, "", "", ""},
    {"EUR exFAT 01.002 Base - AKIA (exFAT)", "pippo26442999.github.io", "EUR", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, false, "01.002", -1, -1, false, false, "", "", "Akirabox", HostSource::name, "", "", ""},
    {"USA exFAT 01.001 Base - DATA (exFAT)", "pippo26442999.github.io", "USA", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, false, "01.001", -1, -1, false, false, "", "", "DataNodes", HostSource::name, "", "", ""},
    {"JPN to EUR Languages exFAT 01.000.300 Base - FileK Std (exFAT)", "pippo26442999.github.io", "JPN", "JPN", "EUR", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, true, "01.000.300", -1, -1, false, false, "", "", "FileKeeper", HostSource::name, "", "", ""},
    {"USA to EUR Languages exFAT 01.011 Base - AKIA (exFAT)", "pippo26442999.github.io", "USA", "USA", "EUR", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, false, "01.011", -1, -1, false, false, "", "", "Akirabox", HostSource::name, "", "", ""},
    {"EUR exFAT 01.000 BackPort backport - AKIA Backport (exFAT)", "pippo26442999.github.io", "EUR", "", "", "", false, true, "", LinkKind::base, true, false, LinkFormat::exfat, false, "01.000", -1, -1, false, false, "", "", "Akirabox", HostSource::name, "", "", ""},
    {"USA to EUR Langs exFAT 01.008.001 BackPort backport - DATA Back", "pippo26442999.github.io", "USA", "USA", "EUR", "", false, true, "", LinkKind::base, true, false, LinkFormat::exfat, false, "01.008.001", -1, -1, false, true, "", "", "DataNodes", HostSource::name, "", "", ""},
    {"exFAT v01.052 Base - Vikingfile part 1", "vikingfile.com", "", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, false, "01.052", -1, 1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"exFAT v01.000.003 Base - Vikingfile", "vikingfile.com", "", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::exfat, false, "01.000.003", -1, -1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"EUR v0.2.5.3 Base - Filecrypt part 1", "filecrypt.cc", "EUR", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "0.2.5.3", -1, 1, false, false, "", "", "Filecrypt", HostSource::name, "", "", ""},
    {"Release 1 Base - Akirabox", "akirabox.com", "", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", 1, -1, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"Release 2 DLCs (PKG \342\200\223 Psykzhack) - Akirabox part 1", "akirabox.com", "", "", "", "", false, false, "", LinkKind::dlc, false, false, LinkFormat::pkg, false, "", 2, 1, false, false, "", "Psykzhack", "Akirabox", HostSource::url, "", "", ""},
    {"USA 10.xx DLC (@Pkykzhack) - Vikingfile", "vikingfile.com", "USA", "", "", "10.xx", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "Psykzhack", "VikingFile", HostSource::url, "", "", ""},
    {"USA 10.01 DLC (@Pkykzhack) - Akirabox", "akirabox.com", "USA", "", "", "10.01", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "Psykzhack", "Akirabox", HostSource::url, "", "", ""},
    {"EUR 10.xx Only DLCs (PKG \342\200\223 DUPLEX) - Akirabox", "akirabox.com", "EUR", "", "", "10.xx", false, false, "", LinkKind::dlc, false, false, LinkFormat::pkg, false, "", -1, -1, false, false, "", "DUPLEX", "Akirabox", HostSource::url, "", "", ""},
    {"USA 9.xx Only DLCs (EMU \342\200\223 Pippo) - 1fichier", "1fichier.com", "USA", "", "", "9.xx", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "EMU", "Pippo", "1fichier", HostSource::url, "", "", ""},
    {"USA 7.xx Game (v01.000)(DLC) - Rootz part 3", "rootz.so", "USA", "", "", "7.xx", false, false, "", LinkKind::game_dlc, false, false, LinkFormat::none, false, "01.000", -1, 3, false, false, "", "", "Rootz", HostSource::url, "", "", ""},
    {"USA 12.xx Game (v01.055) (All DLCs) (APR-EMU) - Vikingfile part", "vikingfile.com", "USA", "", "", "12.xx", false, false, "", LinkKind::game_dlc, false, true, LinkFormat::none, false, "01.055", -1, -1, true, true, "APR-EMU", "", "VikingFile", HostSource::url, "", "", ""},
    {"USA 12.xx Game (v01.004.003) [APR-EMU] [ ALL DLC ] - Mediafire ", "mediafire.com", "USA", "", "", "12.xx", false, false, "", LinkKind::game_dlc, false, true, LinkFormat::none, false, "01.004.003", -1, -1, false, true, "APR-EMU", "", "MediaFire", HostSource::url, "", "", ""},
    {"EUR 12.xx Game (v01.005.000) (DLC Deluxe Edition) - Akirabox pa", "akirabox.com", "EUR", "", "", "12.xx", false, false, "", LinkKind::game_dlc, false, false, LinkFormat::none, false, "01.005.000", -1, -1, true, true, "", "", "Akirabox", HostSource::url, "", "", "Deluxe Edition"},
    {"USA 12.xx Game (v17.661.002) (DLC Premium Edition) - Akirabox p", "akirabox.com", "USA", "", "", "12.xx", false, false, "", LinkKind::game_dlc, false, false, LinkFormat::none, false, "17.661.002", -1, -1, true, true, "", "", "Akirabox", HostSource::url, "", "", "Premium Edition"},
    {"USA 12.xx DLC Multiplayer - Rootz part 1", "rootz.so", "USA", "", "", "12.xx", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, 1, false, false, "", "", "Rootz", HostSource::url, "", "", "Multiplayer"},
    {"USA 9.xx Update 01.003 - Akirabox", "akirabox.to", "USA", "", "", "9.xx", false, false, "", LinkKind::update, false, false, LinkFormat::none, false, "01.003", -1, -1, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"EUR DLC Unlocker - Vikingfile", "vikingfile.com", "EUR", "", "", "", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"USA 10.xx DLC 1 (@Pkykzhack) - Akirabox", "akirabox.com", "USA", "", "", "10.xx", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "Psykzhack", "Akirabox", HostSource::url, "", "", "1"},
    {"4.xx PPSA26344 \342\200\223 v1.008.000 \342\200\223 DLC \342\200\223 95.9 gb \342\200\223 4.xx \342\200\223 ", "akirabox.com", "", "", "", "4.xx", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "1.008.000", -1, -1, false, true, "", "", "Akirabox", HostSource::url, "95.9 GB", "PPSA26344", ""},
    {"DATA (exFAT)", "pippo26442999.github.io", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::exfat, false, "", -1, -1, false, false, "", "", "DataNodes", HostSource::name, "", "", ""},
    {"Filecrypt", "filecrypt.cc", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Filecrypt", HostSource::name, "", "", ""},
    {"Gofile", "gofile.io", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Gofile", HostSource::url, "", "", ""},
    {"AkiraBox", "link-vault.org", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Akirabox", HostSource::name, "", "", ""},
    {"Fpkg - VikingFile", "link-vault.org", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::fpkg, false, "", -1, -1, false, false, "", "", "VikingFile", HostSource::name, "", "", ""},
    {"Fpkg Backport - DataNodes", "link-vault.org", "", "", "", "", false, true, "", LinkKind::base, true, false, LinkFormat::fpkg, false, "", -1, -1, false, false, "", "", "DataNodes", HostSource::name, "", "", ""},
    {"Fpkg Standard - Filed", "link-vault.org", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::fpkg, true, "", -1, -1, false, false, "", "", "FileDitch", HostSource::name, "", "", ""},
    {"4.xx BackPort - DataNodes", "datanodes.to", "", "", "", "", false, true, "4.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "DataNodes", HostSource::url, "", "", ""},
    {"7.xx BackPort - Vault", "datavaults.co", "", "", "", "", false, true, "7.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "DataVaults", HostSource::url, "", "", ""},
    {"Standard 9.xx - BuzzHeavier", "buzzheavier.com", "", "", "", "9.xx", false, false, "", LinkKind::base, true, false, LinkFormat::none, true, "", -1, -1, false, false, "", "", "BuzzHeavier", HostSource::url, "", "", ""},
    {"Dump - AkiraBox", "link-vault.org", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::dump, false, "", -1, -1, false, false, "", "", "Akirabox", HostSource::name, "", "", ""},
    {"Fix - DataNodes", "datanodes.to", "", "", "", "", false, false, "", LinkKind::fix, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "DataNodes", HostSource::url, "", "", ""},
    {"DLC - Filek", "filekeeper.net", "", "", "", "", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "FileKeeper", HostSource::url, "", "", ""},
    {"Viki", "vik1ngfile.site", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"Archive", "archive.org", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "archive.org", HostSource::url, "", "", ""},
    {"Akirabox - pt.7", "akirabox.com", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, 7, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"Akirabox - 4.xx+ - pt.5", "akirabox.com", "", "", "", "4.xx", true, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, 5, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"Viki - DLC", "vik1ngfile.site", "", "", "", "", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"Viki (+Arabic Lang)", "vikingfile.com", "", "", "", "", false, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "+Arabic", "", "VikingFile", HostSource::url, "", "", ""},
    {"Viki - Backport - 4.xx+", "vikingfile.com", "", "", "", "", false, true, "4.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"1fichier (Backport 4.xx)", "1fichier.com", "", "", "", "", false, true, "4.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "1fichier", HostSource::url, "", "", ""},
    {"Archive (Game + DLC)", "archive.org", "", "", "", "", false, false, "", LinkKind::game_dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "archive.org", HostSource::url, "", "", ""},
    {"Archive - 5xx (Game + DLC)", "archive.org", "", "", "", "5.xx", false, false, "", LinkKind::game_dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "archive.org", HostSource::url, "", "", ""},
    {"Archive - FW 10.xx - 10.xx+", "archive.org", "", "", "", "10.xx", true, false, "", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "archive.org", HostSource::url, "", "", ""},
    {"1fichier- 5.xx Backport", "1fichier.com", "", "", "", "", false, true, "5.xx", LinkKind::base, true, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "1fichier", HostSource::url, "", "", ""},
    {"Data - DLC by Psykzhack - DLC", "datanodes.to", "", "", "", "", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "Psykzhack", "DataNodes", HostSource::url, "", "", ""},
    {"FULL GAME UNLOCK (DUPLEX \342\200\223 PKG) - DLC", "akirabox.to", "", "", "", "", false, false, "", LinkKind::dlc, false, false, LinkFormat::pkg, false, "", -1, -1, false, false, "", "DUPLEX", "Akirabox", HostSource::url, "", "", "Full game unlock"},
    {"BASE GAME - akirabox.com", "akirabox.com", "", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"BASE GAME + DLC - akirabox.to", "akirabox.to", "", "", "", "", false, false, "", LinkKind::game_dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"FPKG BACKPORT - akirabox.to", "akirabox.to", "", "", "", "", false, true, "", LinkKind::base, true, false, LinkFormat::fpkg, false, "", -1, -1, false, false, "", "", "Akirabox", HostSource::url, "", "", ""},
    {"Game - vik1ngfile.site", "vik1ngfile.site", "", "", "", "", false, false, "", LinkKind::base, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "VikingFile", HostSource::url, "", "", ""},
    {"DLC - fuckingfast.net", "fuckingfast.net", "", "", "", "", false, false, "", LinkKind::dlc, false, false, LinkFormat::none, false, "", -1, -1, false, false, "", "", "FuckingFast", HostSource::url, "", "", ""},
};

std::string joined(const std::vector<std::string> &v)
{
    std::string out;
    for (const std::string &s : v)
        out += (out.empty() ? "" : ",") + s;
    return out;
}

TEST(LinkMeta, TheResearchVectorsParseExactlyAsTheReference)
{
    ASSERT_EQ(sizeof(kVectors) / sizeof(kVectors[0]), 75u);
    for (const Vector &v : kVectors)
    {
        SCOPED_TRACE(v.name);
        const LinkMeta f = parse_link(v.name, v.url_host);
        EXPECT_EQ(f.region, v.region);
        EXPECT_EQ(f.lang_from, v.lang_from);
        EXPECT_EQ(f.lang_to, v.lang_to);
        EXPECT_EQ(f.fw, v.fw);
        EXPECT_EQ(f.fw_plus, v.fw_plus);
        EXPECT_EQ(f.backport, v.backport);
        EXPECT_EQ(f.backport_target, v.backport_target);
        EXPECT_EQ(f.kind, v.kind);
        EXPECT_EQ(f.kind_inferred, v.kind_inferred);
        EXPECT_EQ(f.all_dlc, v.all_dlc);
        EXPECT_EQ(f.format, v.format);
        EXPECT_EQ(f.standard_build, v.standard);
        EXPECT_EQ(f.version, v.version);
        EXPECT_EQ(f.release, v.release);
        EXPECT_EQ(f.part, v.part);
        EXPECT_EQ(f.part_unknown, v.part_unknown);
        EXPECT_EQ(f.truncated, v.truncated);
        EXPECT_EQ(joined(f.tags), v.tags);
        EXPECT_EQ(f.packager, v.packager);
        EXPECT_EQ(f.host, v.host);
        EXPECT_EQ(f.host_from, v.host_from);
        EXPECT_EQ(f.size_text, v.size_text);
        EXPECT_EQ(f.title_id, v.title_id);
        EXPECT_EQ(f.label, v.label);
        EXPECT_EQ(f.residue, "");
    }
}

TEST(LinkMeta, DecryptPageLinksTakeTheirHostFromTheNameButStayWrapped)
{
    const LinkMeta f = parse_link("USA exFAT 01.005 Base - DATA (exFAT)", "pippo26442999.github.io");
    EXPECT_EQ(f.host, "DataNodes");
    EXPECT_EQ(f.host_from, HostSource::name);
    EXPECT_TRUE(f.wrapped);
    EXPECT_TRUE(is_wrapper_host("link-vault.org"));
    EXPECT_FALSE(is_wrapper_host("akirabox.com"));
    // A real host in the URL wins over the name.
    const LinkMeta g = parse_link("USA 12.xx Base - Akirabox", "vikingfile.com");
    EXPECT_EQ(g.host, "VikingFile");
    EXPECT_EQ(g.host_from, HostSource::url);
    EXPECT_FALSE(g.wrapped);
    // Unknown URL host and no name host: the URL host as is.
    const LinkMeta h = parse_link("USA 12.xx Base", "example.org");
    EXPECT_EQ(h.host, "example.org");
}

TEST(LinkMeta, HostileNamesNeverCrashAndNeverClaimAPart)
{
    const char *names[] = {"", " ", "-", " - - ", "(((", "[[[]]]", "part", "pt.", "part 1234", "v", "v1.",
                           "\xE2\x80\x93", "\xFF\xFE\xC3", "\xE2\x80", "USA to", "BackPort", "FW", "1.xx+",
                           "by", "by @", "(@)", "(PKG \xE2\x80\x93 )", "Release", "Release 99999999999"};
    for (const char *n : names)
    {
        SCOPED_TRACE(n);
        const LinkMeta f = parse_link(n, "");
        EXPECT_FALSE(f.part > 1000);
    }
    const std::string longest(5000, 'x');
    EXPECT_TRUE(parse_link(longest, "").truncated);
    EXPECT_EQ(parse_link("part 1234", "").part, -1);
    EXPECT_EQ(parse_link("Akirabox part 12", "").part, 12);
}

TEST(LinkMeta, FirmwareHelpers)
{
    EXPECT_EQ(fw_need("10.xx"), 1000);
    EXPECT_EQ(fw_console("10.xx"), 1099);
    EXPECT_EQ(fw_need("7.61"), 761);
    EXPECT_EQ(fw_console("7.61"), 761);
    EXPECT_EQ(fw_need(""), -1);
    EXPECT_EQ(fw_need("abc"), -1);
    EXPECT_EQ(fw_family("12.40"), 12);
    EXPECT_EQ(fw_fit("10.xx", "10.xx"), FwFit::runs);
    EXPECT_EQ(fw_fit("10.01", "10.xx"), FwFit::runs);
    EXPECT_EQ(fw_fit("11.xx", "10.xx"), FwFit::too_new);
    EXPECT_EQ(fw_fit("7.61", "7.60"), FwFit::too_new);
    EXPECT_EQ(fw_fit("", "10.xx"), FwFit::unknown);
    EXPECT_EQ(fw_fit("13.xx", ""), FwFit::runs); // no firmware set: nothing ranked or hidden
    // The effective minimum is the backport target.
    EXPECT_EQ(parse_link("USA 7.xx BackPort 4.xx - Rootz", "rootz.so").min_fw(), "4.xx");
    EXPECT_EQ((version_parts("01.055")), (std::vector<int>{1, 55}));
    EXPECT_TRUE(version_parts("01.055") < version_parts("1.100"));
}

// ---- multipart sets ----

ParsedLink pl(int index, const char *name, const char *host)
{
    ParsedLink p;
    p.index = index;
    p.name = name;
    p.meta = parse_link(name, host);
    return p;
}

TEST(PartSets, GroupedByReleaseAndHostNeverByAdjacency)
{
    // Rootz parts interleaved with another host, a single mirror, and a restart.
    const std::vector<ParsedLink> links = {
        pl(0, "USA 12.xx Base - Rootz part 1", "rootz.so"),
        pl(1, "USA 12.xx Base - Akirabox part 1", "akirabox.com"),
        pl(2, "USA 12.xx Base - Rootz part 2", "rootz.so"),
        pl(3, "USA 12.xx Base - Akirabox part 2", "akirabox.com"),
        pl(4, "USA 12.xx Base - 1fichier", "1fichier.com"),
        pl(5, "USA 12.xx Base - Rootz part 3", "rootz.so"),
        pl(6, "EUR 12.xx Base - Rootz part 1", "rootz.so"),
    };
    const PartGrouping g = group_parts(links);
    ASSERT_EQ(g.sets.size(), 3u);
    EXPECT_EQ(g.singles, (std::vector<int>{4}));
    EXPECT_EQ(g.sets[0].host, "Rootz");
    EXPECT_EQ(g.sets[0].links, (std::vector<int>{0, 2, 5}));
    EXPECT_EQ(g.sets[0].status, PartStatus::complete);
    EXPECT_EQ(g.sets[0].range_text(), "1\xE2\x80\x93" "3");
    EXPECT_EQ(g.sets[1].host, "Akirabox");
    EXPECT_EQ(g.sets[1].links, (std::vector<int>{1, 3}));
    EXPECT_EQ(g.sets[2].links, (std::vector<int>{6})); // another release: its own set
    // Download all parts: catalogue order, skipping what is already queued.
    EXPECT_EQ(parts_to_queue(g.sets[0], links), (std::vector<int>{0, 2, 5}));
    EXPECT_EQ(parts_to_queue(g.sets[0], links, [](int i) { return i == 2; }), (std::vector<int>{0, 5}));
}

TEST(PartSets, RestartsGapsAndCutNumbersAreReported)
{
    const std::vector<ParsedLink> restart = {
        pl(0, "EUR 9.xx Base - Vikingfile part 1", "vikingfile.com"),
        pl(1, "EUR 9.xx Base - Vikingfile part 2", "vikingfile.com"),
        pl(2, "EUR 9.xx Base - Vikingfile part 1", "vikingfile.com"),
    };
    PartGrouping g = group_parts(restart);
    ASSERT_EQ(g.sets.size(), 1u);
    EXPECT_EQ(g.sets[0].status, PartStatus::restarts);
    EXPECT_EQ(g.sets[0].runs.size(), 2u);
    EXPECT_EQ(g.sets[0].range_text(), "1\xE2\x80\x93" "2, 1");

    const std::vector<ParsedLink> gaps = {
        pl(0, "EUR 9.xx Base - Akirabox part 1", "akirabox.com"),
        pl(1, "EUR 9.xx Base - Akirabox part 2", "akirabox.com"),
        pl(2, "EUR 9.xx Base - Akirabox part 3", "akirabox.com"),
        pl(3, "EUR 9.xx Base - Akirabox part 5", "akirabox.com"),
    };
    g = group_parts(gaps);
    ASSERT_EQ(g.sets.size(), 1u);
    EXPECT_EQ(g.sets[0].status, PartStatus::gaps);
    EXPECT_EQ(g.sets[0].missing(), (std::vector<int>{4}));

    // 63-byte names: numbers cut off, numbered by position; identical cut names repeat.
    const std::vector<ParsedLink> cut = {
        pl(0, "USA 12.xx Game (v01.004.003) [APR-EMU] [ ALL DLC ] - Mediafire ", "mediafire.com"),
        pl(1, "USA 12.xx Game (v01.004.003) [APR-EMU] [ ALL DLC ] - Mediafire ", "mediafire.com"),
        pl(2, "USA 12.xx Game (v01.004.003) [APR-EMU] [ ALL DLC ] - Mediafire ", "mediafire.com"),
    };
    g = group_parts(cut);
    ASSERT_EQ(g.sets.size(), 1u);
    EXPECT_EQ(g.sets[0].status, PartStatus::unnumbered);
    EXPECT_EQ(g.sets[0].numbers, (std::vector<int>{1, 2, 3}));
    // A single cut name is a single link.
    g = group_parts({cut[0]});
    EXPECT_TRUE(g.sets.empty());
    EXPECT_EQ(g.singles.size(), 1u);
}

// ---- synthetic packages ----

PackageLink plink(int index, const char *name, const char *host, LinkRoute route = LinkRoute::capture,
                 const char *provider = "", const char *url = "")
{
    PackageLink l;
    l.index = index;
    l.name = name;
    l.host = host;
    l.route = route;
    l.provider = provider;
    l.url = url;
    l.needs_browser = route == LinkRoute::capture || route == LinkRoute::browser_only;
    return l;
}

PackageDetail detail(const char *id, const char *title, const char *source, std::vector<PackageLink> links,
                     double size = 0.0, const char *version = "")
{
    PackageDetail d;
    d.package.id = id;
    d.package.title = title;
    d.package.source_name = source;
    d.package.size_bytes = size;
    d.package.version = version;
    d.package.link_count = static_cast<int>(links.size());
    d.links = std::move(links);
    return d;
}

Package package(const char *id, const char *title, const char *title_id, const char *source = "S",
                const char *description = "")
{
    Package p;
    p.id = id;
    p.title = title;
    p.title_id = title_id;
    p.source_name = source;
    p.description = description;
    p.link_count = 1;
    return p;
}

// ---- titles and grouping ----

TEST(GameGroup, TitleNormalisation)
{
    EXPECT_EQ(norm_title("Quake II"), norm_title("Quake 2"));
    EXPECT_EQ(norm_title("Remnant II\xC2\xAE"), "remnant 2");
    EXPECT_EQ(norm_title("Ghost of Y\xC5\x8Dtei"), "ghost of yotei");
    EXPECT_EQ(norm_title("[exFAT] The Last Oricru v01.005"), "the last oricru");
    EXPECT_EQ(norm_title("Assassin's Creed\xE2\x84\xA2"), "assassins creed");
    EXPECT_EQ(norm_title("Ratchet & Clank: Rift Apart"), "ratchet and clank rift apart");
    EXPECT_EQ(norm_title("Hard West P.I. (PS4)"), "hard west pi");
    EXPECT_EQ(norm_title("Yakuza Kiwami 1 + 2"), "yakuza kiwami 1 + 2");
    EXPECT_EQ(norm_title("Little Nightmares lll"), "little nightmares 3");
    EXPECT_EQ(loose_title("Stellar Blade Complete Edition"), "stellar blade");
    EXPECT_EQ(loose_title("Resident Evil 4 Gold Edition"), "resident evil 4");
    EXPECT_EQ(loose_title("Death Stranding Directors Cut"), "death stranding");
    EXPECT_EQ(loose_title("Silent Hill Townfall Deluxe Edition"), "silent hill townfall");
    EXPECT_EQ(loose_title("Deluxe Edition"), "deluxe edition");
    EXPECT_EQ(clean_title("[exFAT] Ghost of Y\xC5\x8Dtei\xE2\x84\xA2 v01.005"), "Ghost of Y\xC5\x8Dtei");
    EXPECT_EQ(description_regions("Region: EUR\nRelease note: x"), (std::vector<std::string>{"EUR"}));
    EXPECT_EQ(description_regions("Tags: PPSA20946, v01.000.027, USA to EUR Langs, 4.xx BackPort"),
              (std::vector<std::string>{"USA"}));
}

TEST(GameGroup, SplitsOnEvidenceAndJoinsRegionsByTitle)
{
    const std::vector<Package> p = {
        package("1", "Turok", "PPSA24558"),
        package("2", "Turok Trilogy Bundle", "PPSA24558"),
        package("3", "Turok 2 Seeds of Evil", "PPSA24560"),
        package("4", "Turok Trilogy Bundle", "PPSA24560"),
        package("5", "F1 25", "PPSA24662"),
        package("6", "No Sleep For Kaname Date", "PPSA24662"),
        package("7", "Wo Long Fallen Dynasty", "PPSA08772", "DLPS", "Region: USA"),
        package("8", "[exFAT] Wo Long: Fallen Dynasty", "PPSA08773", "DLPS", "Region: EUR"),
        package("9", "Some Game Demo", "PPSA00001"),
        package("10", "Some Game", "PPSA00001"),
        package("11", "UFC 5", "PPSA00002"),
        package("12", "EA Sports UFC 5", "PPSA00002"),
    };
    const GameIndex index = group_games(p);
    const auto same = [&](int a, int b) { return index.game_of[static_cast<std::size_t>(a)] == index.game_of[static_cast<std::size_t>(b)]; };
    EXPECT_FALSE(same(0, 1)); // bundle word
    EXPECT_TRUE(same(1, 3));  // the bundle listed under two ids is one game
    EXPECT_FALSE(same(0, 2)); // Turok / Turok 2
    EXPECT_FALSE(same(4, 5)); // wrong id, no shared word
    EXPECT_TRUE(same(6, 7));  // two regions, one game
    EXPECT_FALSE(same(8, 9)); // demo guard
    EXPECT_TRUE(same(10, 11)); // same id, shared words, same numbers
    const GameGroup &wo = index.games[static_cast<std::size_t>(index.game_of[6])];
    EXPECT_EQ(wo.id, "g:wolongfallendynasty");
    EXPECT_EQ(wo.title_ids, (std::vector<std::string>{"PPSA08772", "PPSA08773"}));
    EXPECT_EQ(wo.regions, (std::vector<std::string>{"USA", "EUR"}));
    EXPECT_EQ(wo.title, "Wo Long: Fallen Dynasty"); // a tie: the one with punctuation
    // The id does not depend on the order of the catalogue.
    std::vector<Package> reversed(p.rbegin(), p.rend());
    const GameIndex again = group_games(reversed);
    std::set<std::string> a;
    std::set<std::string> b;
    for (const GameGroup &g : index.games)
        a.insert(g.id);
    for (const GameGroup &g : again.games)
        b.insert(g.id);
    EXPECT_EQ(a, b);
    // The review list names the splits and the cross-id joins.
    const std::vector<ReviewItem> review = review_list(p, index);
    int splits = 0;
    int joins = 0;
    for (const ReviewItem &r : review)
        (r.kind == ReviewItem::Kind::split ? splits : joins) += 1;
    EXPECT_EQ(splits, 4); // PPSA24558, PPSA24560, PPSA24662, PPSA00001
    EXPECT_EQ(joins, 2);  // Wo Long, Turok Trilogy Bundle
}

// ---- the game page, Best and facets ----

GamePage sample_page()
{
    std::vector<PackageDetail> d;
    d.push_back(detail("10", "Game X", "DLPS Catalog",
                       {plink(0, "USA 12.xx Base - Rootz part 1", "rootz.so", LinkRoute::capture, "Rootz", "u0"),
                        plink(1, "USA 12.xx Base - Rootz part 2", "rootz.so", LinkRoute::capture, "Rootz", "u1"),
                        plink(2, "USA 12.xx Base - 1fichier", "1fichier.com", LinkRoute::debrid, "", "u2"),
                        plink(3, "EUR 7.xx BackPort 4.xx - Akirabox", "akirabox.com", LinkRoute::automated,
                             "Akirabox", "u3"),
                        plink(4, "USA 12.xx DLC (@Pkykzhack) - Vikingfile", "vikingfile.com",
                             LinkRoute::capture, "", "u4"),
                        plink(5, "USA exFAT 01.005 Base - DATA (exFAT)", "pippo26442999.github.io",
                             LinkRoute::capture, "", "u5")}));
    d.push_back(detail("20", "Game X v01.005", "Pippo .exFAT",
                       {plink(0, "DataNodes", "pippo26442999.github.io", LinkRoute::capture, "", "u5"),
                        plink(1, "4.xx BackPort - DataNodes", "datanodes.to", LinkRoute::automated, "DataNodes",
                             "u6")},
                       50e9, "v01.005"));
    return build_game_page(d, {"DLPS Catalog", "Pippo .exFAT"});
}

TEST(GamePage, FoldsLinksIntoReleasesAndMirrorsAndShowsEachUrlOnce)
{
    const GamePage page = sample_page();
    EXPECT_EQ(page.links.size(), 8u);
    EXPECT_EQ(page.duplicate_links, 1); // Pippo's "DataNodes" is DLPS's link 5
    EXPECT_EQ(page.unique_links, 7);
    const GameLink &kept = page.links[5];
    ASSERT_EQ(kept.copies.size(), 1u);
    EXPECT_EQ(kept.copies[0], (LinkRef{"20", 0}));
    // Mirrors: Rootz set, 1fichier, Akirabox, Vikingfile DLC, DATA exFAT, Pippo backport.
    EXPECT_EQ(page.mirrors.size(), 6u);
    const Mirror &rootz = page.mirrors[0];
    EXPECT_EQ(rootz.host, "Rootz");
    EXPECT_EQ(rootz.parts(), 2);
    EXPECT_EQ(rootz.parts_text(), "2 parts (1\xE2\x80\x93" "2)");
    EXPECT_EQ(rootz.warning(), "");
    EXPECT_EQ(page.queue_refs(0), (std::vector<LinkRef>{{"10", 0}, {"10", 1}}));
    EXPECT_EQ(page.queue_refs(0, [](const LinkRef &r) { return r.link_index == 0; }),
              (std::vector<LinkRef>{{"10", 1}}));
    // The Rootz set and the 1fichier link are mirrors of one release.
    EXPECT_EQ(page.mirrors[0].release, page.mirrors[1].release);
    EXPECT_EQ(page.sections[static_cast<int>(Section::dlc)].size(), 1u);
    const Release &dlc = page.releases[static_cast<std::size_t>(page.sections[static_cast<int>(Section::dlc)][0])];
    EXPECT_EQ(dlc.subheader(), "@Psykzhack");
    EXPECT_EQ(page.releases[0].header(page), "USA \xC2\xB7 12.xx \xC2\xB7 Base \xC2\xB7 DLPS Catalog");
    EXPECT_EQ(page.regions(), (std::vector<std::string>{"USA", "EUR"}));
}

TEST(Ranking, DebridBeatsBrowserCaptureAndTheReasonSaysWhy)
{
    GamePage page = sample_page();
    LinkPrefs prefs;
    prefs.firmware = "12.xx";
    prefs.region = "USA";
    rank_page(&page, prefs);
    ASSERT_GE(page.best, 0);
    EXPECT_EQ(page.mirrors[static_cast<std::size_t>(page.best)].host, "1fichier");
    EXPECT_EQ(page.best_chips, (std::vector<std::string>{"Debrid", "USA", "12.xx", "1 file"}));
    EXPECT_EQ(page.best_why, "debrid: fast, no captcha, runs on your 12.xx, your region, single file");
    // Inside the release the debrid single comes before the Rootz set.
    const Release &r = page.releases[static_cast<std::size_t>(page.mirrors[0].release)];
    EXPECT_EQ(page.mirrors[static_cast<std::size_t>(r.mirrors.front())].host, "1fichier");
}

TEST(Ranking, TooNewIsLastAndPreferencesReorder)
{
    std::vector<Candidate> c(4);
    c[0].tier = LinkTier::debrid;
    c[0].fw = "12.xx";
    c[0].region = "USA";
    c[1].tier = LinkTier::supported;
    c[1].fw = "4.xx";
    c[1].backport = true;
    c[1].region = "EUR";
    c[1].index = 1;
    c[2].tier = LinkTier::automated;
    c[2].region = "EUR";
    c[2].parts = 3;
    c[2].status = PartStatus::complete;
    c[2].index = 2;
    c[3].tier = LinkTier::native_pkg;
    c[3].fw = "13.xx";
    c[3].index = 3;
    LinkPrefs prefs;
    prefs.firmware = "10.xx";
    Ranking r = rank_links(c, prefs);
    // native .pkg needs 13.xx: last; debrid needs 12.xx: too new as well.
    EXPECT_EQ(r.order, (std::vector<int>{2, 1, 3, 0}));
    EXPECT_EQ(r.too_new, 2);
    EXPECT_EQ(r.summary(" - "), "Automatic - EUR - 3 parts");
    EXPECT_EQ(r.why, "Wings DL fetches it by itself, firmware not stated");
    // No firmware set: native first, then debrid.
    prefs.firmware.clear();
    r = rank_links(c, prefs);
    EXPECT_EQ(r.order, (std::vector<int>{3, 0, 2, 1}));
    // Prefer debrid off: automated before debrid, debrid before browser.
    prefs.prefer_debrid = false;
    r = rank_links(c, prefs);
    EXPECT_EQ(r.order, (std::vector<int>{3, 2, 0, 1}));
    // Hidden hosts are never offered.
    for (Candidate &x : c)
        x.host = "H" + std::to_string(x.index);
    prefs.hidden_hosts = {"H3"};
    r = rank_links(c, prefs);
    EXPECT_EQ(r.order.size(), 3u);
    EXPECT_EQ(r.best, 2);
    // Region and format preferences inside one tier; fewer parts; known size; newer version.
    std::vector<Candidate> same(4);
    for (int i = 0; i < 4; ++i)
    {
        same[static_cast<std::size_t>(i)].tier = LinkTier::supported;
        same[static_cast<std::size_t>(i)].index = i;
    }
    same[0].region = "EUR";
    same[1].region = "USA";
    same[1].parts = 4;
    same[1].status = PartStatus::complete;
    same[2].region = "USA";
    same[2].version = "01.002";
    same[3].region = "USA";
    same[3].version = "01.010";
    same[2].format = LinkFormat::exfat;
    LinkPrefs p2;
    p2.region = "USA";
    EXPECT_EQ(rank_links(same, p2).order, (std::vector<int>{3, 2, 1, 0}));
    p2.format = LinkFormat::exfat;
    EXPECT_EQ(rank_links(same, p2).order, (std::vector<int>{2, 3, 1, 0}));
    EXPECT_TRUE(rank_links({}, p2).text().empty());
}

TEST(Facets, CountMirrorsAndFilterWithReasons)
{
    GamePage page = sample_page();
    LinkPrefs prefs;
    prefs.firmware = "10.xx";
    rank_page(&page, prefs);
    const Facets f = page_facets(page, prefs);
    EXPECT_EQ(f.total, 6);
    EXPECT_TRUE(f.show_regions());
    ASSERT_GE(f.regions.size(), 2u);
    EXPECT_EQ(f.regions.front().value, "USA");
    EXPECT_EQ(f.regions.back().value, "?");
    EXPECT_EQ(f.fw_too_new, 3); // the three 12.xx mirrors
    EXPECT_EQ(f.fw_runs, 2);    // the 4.xx backports
    EXPECT_EQ(f.fw_unknown, 1); // the exFAT link says no firmware
    EXPECT_EQ(f.no_browser, 3); // debrid + two automated
    EXPECT_EQ(f.single_file, 5);
    EXPECT_TRUE(f.show_formats() == false); // exFAT is the only known format
    MirrorFilter filter;
    filter.runs_on_my_fw = true;
    FilterResult r = filter_mirrors(page, filter, prefs);
    EXPECT_EQ(r.mirrors.size(), 3u);
    EXPECT_EQ(r.hidden_too_new, 3);
    EXPECT_EQ(r.lowest_needed, "12.xx");
    filter = MirrorFilter{};
    filter.no_browser = true;
    filter.single_file = true;
    EXPECT_EQ(filter_mirrors(page, filter, prefs).mirrors.size(), 3u);
    filter = MirrorFilter{};
    filter.region = "?";
    EXPECT_EQ(filter_mirrors(page, filter, prefs).mirrors.size(), 1u);
    filter = MirrorFilter{};
    filter.source = "Pippo .exFAT";
    EXPECT_EQ(filter_mirrors(page, filter, prefs).mirrors.size(), 1u);
    filter = MirrorFilter{};
    filter.section = static_cast<int>(Section::dlc);
    EXPECT_EQ(filter_mirrors(page, filter, prefs).mirrors.size(), 1u);
    prefs.hidden_hosts = {"Rootz"};
    filter = MirrorFilter{};
    r = filter_mirrors(page, filter, prefs);
    EXPECT_EQ(r.hidden_hosts, 1);
    EXPECT_EQ(r.mirrors.size(), 5u);
}

// ---- the recorded catalogue ----

std::string samples_dir()
{
    if (const char *env = std::getenv("WINGS_SAMPLES"))
        return env;
    return std::string(HUI_SOURCE_DIR) + "/../../recon/samples";
}

bool read_sample(const std::string &name, std::string *out)
{
    std::ifstream file(samples_dir() + "/" + name, std::ios::binary);
    if (!file)
        return false;
    std::ostringstream text;
    text << file.rdbuf();
    *out = text.str();
    return true;
}

double seconds_since(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

TEST(LinksLibrary, TheWholeRecordedCatalogueMatchesTheResearch)
{
    std::string library;
    if (!read_sample("library.json", &library))
        GTEST_SKIP() << "recon/samples/library.json is not reachable from here";
    auto replay = std::make_shared<wings::http::ReplayTransport>();
    replay->add("GET", "/api/health", 200,
                R"({"status":"running","port":6970,"downloadOnly":false,"nativePkgHandoff":true,"version":"1.11.0"})");
    replay->add("GET", "/api/library", 200, library);
    PegasusBackend backend(replay, "127.0.0.1:6970");
    const Result<std::vector<Package>> all = backend.library();
    ASSERT_TRUE(all.ok());
    ASSERT_EQ(all.value.size(), 2962u);
    std::vector<PackageDetail> details;
    details.reserve(all.value.size());
    for (const Package &p : all.value)
    {
        const Result<PackageDetail> d = backend.package(p.id);
        ASSERT_TRUE(d.ok());
        details.push_back(d.value);
    }

    // 1. Every link parses; coverage equals the research's section 1.6.
    const auto t_parse = std::chrono::steady_clock::now();
    long links = 0, host = 0, region = 0, fw = 0, part = 0, version = 0, format = 0, explicit_kind = 0;
    long residue = 0, wrapped = 0;
    std::map<PartStatus, long> sets;
    long set_count = 0;
    std::vector<std::vector<ParsedLink>> parsed(details.size());
    for (std::size_t i = 0; i < details.size(); ++i)
    {
        parsed[i] = parse_links(details[i].links);
        for (const ParsedLink &l : parsed[i])
        {
            const LinkMeta &f = l.meta;
            ++links;
            host += f.host.empty() ? 0 : 1;
            region += f.region.empty() ? 0 : 1;
            fw += f.min_fw().empty() ? 0 : 1;
            part += f.has_part() ? 1 : 0;
            version += f.version.empty() ? 0 : 1;
            format += f.format == LinkFormat::none ? 0 : 1;
            explicit_kind += f.kind_inferred ? 0 : 1;
            residue += f.residue.empty() ? 0 : 1;
            wrapped += f.wrapped ? 1 : 0;
        }
        for (const PartSet &s : group_parts(parsed[i]).sets)
        {
            ++sets[s.status];
            ++set_count;
        }
    }
    const double parse_seconds = seconds_since(t_parse);
    std::printf("[links] %ld links: host %ld region %ld fw/bp %ld part %ld version %ld format %ld kind %ld "
                "residue %ld wrapped %ld; %ld sets (complete %ld restarts %ld gaps %ld unnumbered %ld) in %.2f s\n",
                links, host, region, fw, part, version, format, explicit_kind, residue, wrapped, set_count,
                sets[PartStatus::complete], sets[PartStatus::restarts], sets[PartStatus::gaps],
                sets[PartStatus::unnumbered], parse_seconds);
    EXPECT_EQ(links, 35559);
    EXPECT_EQ(host, 35559);
    EXPECT_EQ(region, 27061);
    EXPECT_EQ(fw, 23624);
    EXPECT_EQ(part, 18727);
    EXPECT_EQ(version, 5750);
    EXPECT_EQ(format, 5503);
    EXPECT_EQ(explicit_kind, 35559 - 10083);
    EXPECT_EQ(residue, 0);
    EXPECT_EQ(set_count, 4227);
    EXPECT_EQ(sets[PartStatus::complete], 3944);
    EXPECT_EQ(sets[PartStatus::restarts], 225);
    EXPECT_EQ(sets[PartStatus::unnumbered], 30);
    EXPECT_EQ(sets[PartStatus::gaps], 28);

    // 2. Grouping: 1,084 games over the 2,945 packages with links, 222 cross-id
    // games, 26 split titleIds, none of the known bad merges.
    const auto t_group = std::chrono::steady_clock::now();
    std::vector<Package> games_in;
    std::vector<std::size_t> detail_of;
    for (std::size_t i = 0; i < all.value.size(); ++i)
    {
        if (all.value[i].link_count > 0)
        {
            games_in.push_back(all.value[i]);
            detail_of.push_back(i);
        }
    }
    EXPECT_EQ(games_in.size(), 2945u);
    const GameIndex index = group_games(games_in);
    const std::vector<ReviewItem> review = review_list(games_in, index);
    const double group_seconds = seconds_since(t_group);
    long splits = 0, joins = 0;
    for (const ReviewItem &r : review)
        (r.kind == ReviewItem::Kind::split ? splits : joins) += 1;
    std::printf("[games] %zu games, %ld cross-titleId joins, %ld split titleIds in %.2f s\n", index.games.size(),
                joins, splits, group_seconds);
    EXPECT_EQ(index.games.size(), 1084u);
    EXPECT_EQ(joins, 222);
    EXPECT_EQ(splits, 26);
    std::set<std::string> ids;
    for (const GameGroup &g : index.games)
        ids.insert(g.id);
    EXPECT_EQ(ids.size(), index.games.size()); // game ids are unique
    const auto game_with = [&](const char *title)
    {
        for (std::size_t i = 0; i < games_in.size(); ++i)
            if (games_in[i].title == title)
                return index.game_of[i];
        ADD_FAILURE() << "no package titled " << title;
        return -1;
    };
    const int gta3 = game_with("Grand Theft Auto III The Definitive Edition");
    const int sa = game_with("Grand Theft Auto San Andreas The Definitive Edition");
    const int vc = game_with("Grand Theft Auto Vice City The Definitive Edition");
    const int trilogy = game_with("Grand Theft Auto The Trilogy The Definitive Edition");
    EXPECT_EQ(std::set<int>({gta3, sa, vc, trilogy}).size(), 4u);
    EXPECT_EQ(gta3, game_with("Grand Theft Auto 3 The Definitive Edition"));
    const int t1 = game_with("Turok");
    const int t2 = game_with("Turok 2 Seeds of Evil");
    const int t3 = game_with("Turok 3 Shadow of Oblivion");
    const int tb = game_with("Turok Trilogy Bundle");
    EXPECT_EQ(std::set<int>({t1, t2, t3, tb}).size(), 4u);
    EXPECT_EQ(index.games[static_cast<std::size_t>(tb)].title_ids.size(), 3u);

    // 3. Every game page builds, ranks and filters.
    const auto t_pages = std::chrono::steady_clock::now();
    long releases = 0, mirrors = 0, shown = 0, duplicates = 0, with_best = 0;
    LinkPrefs prefs;
    prefs.firmware = "10.xx";
    prefs.region = "USA";
    for (const GameGroup &g : index.games)
    {
        std::vector<PackageDetail> d;
        for (const int p : g.packages)
            d.push_back(details[detail_of[static_cast<std::size_t>(p)]]);
        GamePage page = build_game_page(d);
        rank_page(&page, prefs);
        const Facets f = page_facets(page, prefs);
        MirrorFilter filter;
        filter.runs_on_my_fw = true;
        const FilterResult r = filter_mirrors(page, filter, prefs);
        EXPECT_EQ(static_cast<int>(r.mirrors.size()) + r.hidden_too_new <= f.total, true);
        releases += static_cast<long>(page.releases.size());
        mirrors += static_cast<long>(page.mirrors.size());
        shown += page.unique_links;
        duplicates += page.duplicate_links;
        with_best += page.best >= 0 ? 1 : 0;
        for (int m = 0; m < static_cast<int>(page.mirrors.size()); ++m)
            EXPECT_FALSE(page.queue_refs(m).empty());
    }
    const double page_seconds = seconds_since(t_pages);
    std::printf("[pages] %ld releases, %ld mirrors, %ld links shown, %ld duplicate copies hidden, "
                "%ld games with a Best in %.2f s\n",
                releases, mirrors, shown, duplicates, with_best, page_seconds);
    EXPECT_EQ(shown + duplicates, 35559);
    EXPECT_LE(duplicates, 1415); // URL copies inside a game (research 3.4); set parts are never hidden
    EXPECT_GT(duplicates, 1000);
    // Bounds under the sanitizers (the console runs this only on change, per game).
    EXPECT_LT(parse_seconds, 10.0);
    EXPECT_LT(group_seconds, 5.0);
    EXPECT_LT(page_seconds, 20.0);
}

} // namespace
} // namespace orbit
