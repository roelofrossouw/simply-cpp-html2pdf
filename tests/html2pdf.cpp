// sc::html2pdf: pages cut between lines, hard breaks, the table of contents' pages, and what the
// file holds (pages, links, bookmarks, information).
#include <sc/html2pdf/html2pdf.h>
#include <sc/pdflite/document.h>
#include <sc/pdflite/reader.h>
#include <sc/core/base64.h>

#include "sc_test.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>

namespace {
    const auto directory = std::filesystem::temp_directory_path() / "sc-html2pdf-test";

    std::string read(const std::filesystem::path &path) {
        std::ifstream file{path, std::ios::binary};
        return {std::istreambuf_iterator<char>{file}, {}};
    }

    bool contains(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

    // A page's content, its streams decoded one after another.
    std::string page_content(const sc::pdflite::reader &pdf, const std::size_t index) {
        using namespace sc::pdflite;
        const auto page = pdf.page(index);
        const auto *contents = page.find("Contents");
        if (!contents) return {};
        std::vector<object> parts;
        const bool one = contents->is<reference>() && pdf.is_stream(contents->as<reference>().id);
        if (const object resolved = one ? *contents : pdf.resolve(*contents); resolved.is<array>()) {
            for (const auto &part: resolved.as<array>()) parts.push_back(part);
        } else {
            parts.push_back(resolved);
        }
        std::string out;
        for (const auto &part: parts)
            if (part.is<reference>())
                if (const auto data = pdf.stream(part.as<reference>().id)) out += pdf.decoded(*data);
        return out;
    }

    std::size_t count(const std::string &text, const std::string &part) {
        std::size_t found = 0;
        for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++found;
        return found;
    }

    // A page's width in points (its MediaBox).
    double page_width(const sc::pdflite::reader &pdf, const std::size_t index) {
        using namespace sc::pdflite;
        const auto box = pdf.resolve(*pdf.page(index).find("MediaBox")).as<array>();
        const auto &right = box[2];
        return right.is<double>() ? right.as<double>() : static_cast<double>(right.as<std::int64_t>());
    }

    // Paragraphs enough for several pages.
    std::string paragraphs(const int many, const std::string &word = "Lorem") {
        std::string out;
        for (int i = 0; i < many; ++i) out += "<p>" + word + " " + std::to_string(i) + " ipsum dolor sit amet, consectetur adipiscing elit.</p>";
        return out;
    }
}

int main() {
    std::filesystem::create_directories(directory);

    SECTION("Long content flows onto more pages, cut between lines");
    {
        const sc::html2pdf::converter pdf{paragraphs(120)};
        CHECK_LT(1u, pdf.page_count());
        const auto &cuts = pdf.cuts();
        CHECK_EQ(cuts.front().top, 0.0);
        for (std::size_t i = 1; i < cuts.size(); ++i) CHECK_EQ(cuts[i].top, cuts[i - 1].bottom);
        CHECK_EQ(sc::html2pdf::converter{"<p>short</p>"}.page_count(), 1u);
    }

    SECTION("A section starts a new page; break styles too");
    {
        const sc::html2pdf::converter pdf{"<p>one</p><section>Second</section><p>two</p><div style='page-break-before: always'>three</div>"};
        CHECK_EQ(pdf.page_count(), 3u);
        const sc::html2pdf::converter first{"<section>First</section><p>at the top already</p>"};
        CHECK_EQ(first.page_count(), 1u); // no empty page before it
    }

    SECTION("A section right after a table: the table's last line stays with it");
    {
        // Each table ends where the next section starts; its last row's text reaches a little
        // past that (its descender), which mustn't push the row onto a page of its own. Each part
        // is well short of a page, in whichever font the system has for sans-serif.
        std::string html;
        for (int part = 0; part < 3; ++part) {
            html += "<section>Part " + std::to_string(part) + "</section><h2>Part " + std::to_string(part) + "</h2>";
            for (int i = 0; i < 8; ++i)
                html += "<p>Lorem ipsum dolor sit amet, consectetur adipiscing elit, sed do eiusmod tempor incididunt ut labore et dolore "
                        "magna aliqua. Ut enim ad minim veniam, quis nostrud exercitation ullamco laboris.</p>";
            html += "<table style='width:100%;border-collapse:collapse'>";
            for (int row = 0; row < 10; ++row)
                html += "<tr><td style='border-top:1px solid #999'>Item " + std::to_string(row) + "</td><td align=right style='border-top:1px solid #999'>" +
                        std::to_string(row * 10) + ".00</td></tr>";
            html += "</table>";
        }
        sc::html2pdf::options settings;
        settings.margins.first_top.reset();
        const sc::html2pdf::converter pdf{"<!DOCTYPE html><html><body style='font-family:sans-serif;font-size:10pt'>" + html + "</body></html>", settings};
        CHECK_EQ(pdf.page_count(), 3u); // a page a section
        for (const auto &page: pdf.cuts()) CHECK_LT(100.0, page.bottom - page.top); // no page with just the last row
    }

    SECTION("The first page's top margin leaves room for a letterhead");
    {
        sc::html2pdf::options tall, flat;
        flat.margins.first_top.reset();
        const auto many = paragraphs(60);
        const sc::html2pdf::converter letterhead{many, tall}, plain{many, flat};
        CHECK_LT(letterhead.cuts().front().bottom, plain.cuts().front().bottom);
    }

    SECTION("A table of contents on page 2 pushes the content after it");
    {
        sc::html2pdf::options settings;
        settings.toc_page = 2;
        std::string html = "<subtitle>Part one</subtitle><section>Introduction</section>" + paragraphs(30) +
                           "<section alt='The middle'>Middle</section>" + paragraphs(30) + "<section>End</section><p>fin</p>";
        const sc::html2pdf::converter pdf{html, settings};
        CHECK_EQ(pdf.page_count(), static_cast<unsigned>(pdf.cuts().size()) + 1);
        const auto path = directory / "toc.pdf";
        pdf.save(path);
        const auto file = read(path);
        CHECK(contains(file, "/Type /Outlines"));
        CHECK(contains(file, "/Title (Part one)"));
        CHECK(contains(file, "/Title (The middle)")); // its alt
        CHECK_LT(std::size_t{2}, count(file, "/Subtype /Link")); // the contents' entries
    }

    SECTION("Headers and footers with page numbers; links and information");
    {
        sc::html2pdf::options settings;
        settings.header = "<p id='P1Head'>First page</p><p id='POHead'>Page #Page# of #ToPage#</p>";
        settings.footer = "<p><a href='https://example.com'>example.com</a></p>";
        settings.metadata["Author"] = "html2pdf test";
        settings.protection.reset();
        const sc::html2pdf::converter pdf{"<html><head><title>Report</title></head><body>" + paragraphs(80) + "<p id='end'>The end</p><p><a href='#end'>to the end</a></p></body></html>", settings};
        const auto path = directory / "headers.pdf";
        pdf.save(path);
        const auto file = read(path);
        CHECK(file.starts_with("%PDF-"));
        CHECK(contains(file, "/Count " + std::to_string(pdf.page_count())));
        CHECK(contains(file, "/URI (https://example.com)"));
        CHECK_EQ(count(file, "/URI (https://example.com)"), static_cast<std::size_t>(pdf.page_count())); // one per footer
        CHECK(contains(file, "/Title (Report)"));
        CHECK(contains(file, "/Author (html2pdf test)"));
        CHECK(contains(file, "/Producer (simply-cpp-html2pdf "));
        CHECK(contains(file, "simply-cpp-pdflite " + std::string{sc::pdflite::version()})); // in brackets after it
        CHECK(contains(file, "/Dest")); // #end
    }

    SECTION("Headers and footers laid out once for the pages that show the same: each page's own number");
    {
        // Laid out once for each section and length of page number, the number put in afterwards.
        // Digits in the text (2026, the section names) mustn't be taken for it.
        sc::html2pdf::options settings;
        settings.builtin_fonts = true; // text written as it is, to be found in the pages
        settings.header = "<table style='width: 100%'><tr><td>Version 2026-11 #section#</td><td style='text-align: right'>Page #Page#/#ToPage#</td></tr></table>";
        settings.footer = "<p style='text-align: center'>#Page# - 10 - 0 - #section#</p>";
        std::string html;
        for (int part = 1; part <= 3; ++part) html += "<section>Part " + std::to_string(part) + "</section>" + paragraphs(120);
        const sc::html2pdf::converter pdf{html, settings};
        CHECK_LT(12u, pdf.page_count()); // one and two digits
        const auto path = directory / "numbered.pdf";
        pdf.save(path);
        const sc::pdflite::reader read_back{path};
        bool all = true;
        for (unsigned page = 1; page <= pdf.page_count(); ++page) {
            const auto text = page_content(read_back, page - 1);
            const auto number = std::to_string(page);
            const bool right = contains(text, "(" + number + "/" + std::to_string(pdf.page_count()) + ") Tj") && contains(text, "(" + number + ") Tj") &&
                               contains(text, "(2026-11) Tj");
            if (!right) CHECK_MSG(right, "page " + number + "'s header and footer");
            all = all && right;
        }
        CHECK(all);
    }

    SECTION("Images: a footer's logo written once for every page; a big PNG scaled down to 150 pixels an inch");
    {
        // banner.png is 600 by 200 pixels, shown at most 2 inches wide (192 px): 300 by 100 at 150 per inch.
        const std::string banner = SC_HTML2PDF_TEST_BANNER;
        sc::html2pdf::options settings;
        settings.footer = "<img src='" + banner + "' style='width: 96px'>";
        const sc::html2pdf::converter pdf{"<img src='" + banner + "' style='width: 192px'>" + paragraphs(80), settings};
        CHECK_LT(2u, pdf.page_count());
        const auto path = directory / "images.pdf";
        pdf.save(path);
        auto file = read(path);
        CHECK_EQ(count(file, "/Subtype /Image"), std::size_t{1});
        CHECK(contains(file, "/Width 300 /Height 100 "));

        settings.image_resolution = 0; // kept as it is
        sc::html2pdf::converter{"<img src='" + banner + "' style='width: 192px'>" + paragraphs(80), settings}.save(path);
        file = read(path);
        CHECK_EQ(count(file, "/Subtype /Image"), std::size_t{1});
        CHECK(contains(file, "/Width 600 /Height 200 "));
    }

    SECTION("A section whose text is an image's path: the image in #section#, its alt in the table of contents");
    {
        const std::string banner = SC_HTML2PDF_TEST_BANNER;
        sc::html2pdf::options settings;
        settings.header = "<table><tr><td style='width: 100px'>#section#</td></tr></table>";
        settings.toc_page = 1;
        const auto path = directory / "section-image.pdf";
        sc::html2pdf::converter{"<section alt='Details of Brokerage'>\n  " + banner + "\n</section>" + paragraphs(20), settings}.save(path);
        auto file = read(path);
        CHECK_EQ(count(file, "/Subtype /Image"), std::size_t{1}); // the banner in the header, written once
        CHECK(contains(file, "Details of Brokerage"));             // the table of contents and outline
        CHECK(!contains(file, "banner.png"));                      // the path itself isn't text anywhere

        // A section of text shows its text, as before.
        sc::html2pdf::converter{"<section alt='Cover'>Cover page</section>" + paragraphs(20), settings}.save(path);
        file = read(path);
        CHECK_EQ(count(file, "/Subtype /Image"), std::size_t{0});
    }

    SECTION("Built-in fonts: nothing embedded");
    {
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.header = "<p style='font-family: serif'>Page #Page#</p>";
        const auto path = directory / "builtin.pdf";
        sc::html2pdf::converter{"<h1>Café</h1><p style='font-family: Arial'>Plain text, € and “quotes”.</p><pre>code</pre>", settings}.save(path);
        const auto file = read(path);
        CHECK(contains(file, "/BaseFont /Helvetica-Bold")); // the h1
        CHECK(contains(file, "/BaseFont /Times-Roman"));    // the header
        CHECK(contains(file, "/BaseFont /Courier"));        // pre
        CHECK(!contains(file, "/FontFile"));
    }

    SECTION("The PDF as bytes, as save() writes it");
    {
        const sc::html2pdf::converter pdf{"<html><head><title>In memory</title></head><body>" + paragraphs(40) + "</body></html>"};
        const auto bytes = pdf.bytes();
        const auto path = directory / "bytes.pdf";
        pdf.save(path);
        CHECK(bytes.starts_with("%PDF-"));
        CHECK(contains(bytes, "/Title (In memory)"));
        CHECK_EQ(bytes.size(), read(path).size());
    }

    SECTION("Passwords");
    {
        sc::html2pdf::options settings;
        settings.protection = sc::pdflite::protection{.user_password = "secret"};
        const auto path = directory / "locked.pdf";
        sc::html2pdf::converter{"<p>hidden</p>", settings}.save(path);
        CHECK(contains(read(path), "/Encrypt"));
    }

    SECTION("A check called while laying out and writing; one that throws stops it, leaving no file");
    {
        int calls = 0;
        const sc::html2pdf::converter pdf{paragraphs(200), {}, [&] { ++calls; }};
        const int laid_out = calls;
        CHECK(laid_out >= 5);
        const auto path = directory / "checked.pdf";
        pdf.save(path);
        CHECK(calls >= laid_out + static_cast<int>(pdf.page_count())); // at least once a page
        CHECK(std::filesystem::exists(path));

        // Stopped while laying out: the exception comes out as it is.
        int left = 3;
        CHECK_THROWS_AS(sc::html2pdf::converter(paragraphs(200), {}, [&] { if (--left == 0) throw std::range_error{"stop"}; }), std::range_error);

        // Stopped while writing: no half-written file.
        bool stopping = false;
        const sc::html2pdf::converter stopped{paragraphs(200), {}, [&] { if (stopping) throw std::range_error{"stop"}; }};
        stopping = true;
        CHECK_THROWS_AS(stopped.save(path), std::range_error);
        CHECK(!std::filesystem::exists(path));
        CHECK_THROWS_AS((void) stopped.bytes(), std::range_error);
    }

    SECTION("A border on one side of a cell is one band, with nothing drawn for the other sides");
    {
        // Was a ring whose inner edge lay on the outer one at the top, bottom and left: bands of no
        // width that Adobe Reader painted as hairlines, a box round every cell.
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        const sc::html2pdf::converter pdf{"<table style='border-collapse: collapse'><tr>"
                               "<td style='border-right: 1px solid #ff0000'>Caption</td><td>Value</td>"
                               "<td style='border: 2px solid #0000ff'>Boxed</td></tr></table>",
                               settings};
        const auto path = directory / "one-side.pdf";
        pdf.save(path);
        const auto text = page_content(sc::pdflite::reader{path}, 0);
        // Each fill in a colour: its path's subpaths (one m apiece) and points.
        const auto fills = [&](const std::string &colour) {
            std::vector<std::pair<std::size_t, std::size_t>> out; // subpaths, points
            for (auto at = text.find(colour); at != std::string::npos; at = text.find(colour, at + 1)) {
                const auto end = text.find("\nf", at);
                if (end == std::string::npos) break;
                const auto shape = text.substr(at, end - at);
                out.emplace_back(count(shape, " m"), count(shape, " m") + count(shape, " l"));
            }
            return out;
        };
        // The cells either side of a collapsed border each draw it (litehtml since sc-litehtml
        // 4.3), in the same place: the red band twice, the blue box's left side once more.
        const auto red = fills("1 0 0 rg");
        CHECK_EQ(std::size_t{2}, red.size());
        for (const auto &[subpaths, points]: red) {
            CHECK_EQ(std::size_t{1}, subpaths); // one subpath: the right-hand band
            CHECK_EQ(std::size_t{4}, points);   // a rectangle, no edges of no width beside it
        }
        const auto blue = fills("0 0 1 rg");
        CHECK_EQ(std::size_t{1}, std::ranges::count_if(blue, [](const auto &fill) { return fill.first == 2; })); // the box: still one ring
        for (const auto &[subpaths, points]: blue)
            if (subpaths != 2) CHECK_EQ(std::size_t{4}, points); // the neighbour's band: a rectangle
    }

    SECTION("Colours with a channel of 0x99 (#900, #990000)");
    {
        // #900's green and blue once came back from sc::color a hair below 0, and sc::pdflite
        // refused the page ("a colour channel outside 0 to 1").
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        const sc::html2pdf::converter pdf{"<p style='color: #900'>Warning</p><p style='background: #990000; color: #f90'>Also</p>",
                               settings};
        const auto path = directory / "colour-0x99.pdf";
        pdf.save(path);
        const auto text = page_content(sc::pdflite::reader{path}, 0);
        CHECK(contains(text, "0.6 0 0 rg"));
        CHECK(contains(text, "1 0.6 0 rg"));
    }

    SECTION("A table of contents of headings, linked to them; the outline the same");
    {
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.toc_page = 2;
        settings.toc_headings = "h2, h3";
        settings.toc_title = "Contents";
        const std::string html = "<h1>Title</h1>" + paragraphs(5) + "<h2 id='first-part'>First part</h2>" + paragraphs(40) +
                                 "<h3 id='a-detail'>A detail &amp; more</h3>" + paragraphs(5) + "<h2>Second part</h2>" + paragraphs(5);
        const sc::html2pdf::converter pdf{html, settings};
        const auto path = directory / "toc-headings.pdf";
        pdf.save(path);
        const sc::pdflite::reader file{path};
        const auto toc = page_content(file, 1);
        CHECK(contains(toc, "(Contents)"));
        CHECK(contains(toc, "(First)")); // the built-in fonts' text is written word by word
        CHECK(contains(toc, "(&)"));
        CHECK(contains(toc, "(Second)"));
        CHECK(!contains(toc, "(Title)")); // h1 isn't asked for
        CHECK_EQ(count(read(path), "/Subtype /Link"), std::size_t{3}); // an entry each
        const auto outlines = file.resolve(file.catalog().at("Outlines")).as<sc::pdflite::dictionary>();
        CHECK(outlines.contains("First"));
        // The section's heading on the page its entry says.
        std::size_t second = 0;
        for (std::size_t i = 2; i < file.page_count(); ++i)
            if (contains(page_content(file, i), "(Second)")) second = i + 1;
        CHECK(second > 2 && contains(toc, "(" + std::to_string(second) + ")"));
    }

    SECTION("Runs: landscape pages among portrait ones, numbered, listed and linked across them");
    {
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.toc_page = 2;
        settings.toc_headings = "h2";
        settings.margins.first_top = 10;
        settings.footer = "<p style='text-align: right'>Footword #Page# of #ToPage#</p>";
        settings.css = "table { border-collapse: collapse } th { background-color: #cc0000; color: #ffffff; padding: 3pt } td { padding: 3pt }";
        std::string wide = "<h2 id='wide'>Widepart</h2><table style='width: 100%'><thead><tr><th>HeadCell</th><th>B</th></tr></thead><tbody>";
        for (int i = 0; i < 90; ++i) wide += "<tr><td>Row " + std::to_string(i) + "</td><td>" + std::to_string(i) + "</td></tr>";
        wide += "</tbody></table>";
        const std::vector<sc::html2pdf::run> runs{
            {"<html><head><title>Runs</title></head><body><h2>Firstpart</h2><p><a href='#wide'>to the wide part</a></p>" + paragraphs(5) + "</body></html>"},
            {wide, sc::graphics::orientation::landscape},
            {"<h2>Lastpart</h2>" + paragraphs(3)}};
        const sc::html2pdf::converter pdf{runs, settings};
        const auto path = directory / "runs.pdf";
        pdf.save(path);
        const sc::pdflite::reader file{path};
        CHECK_EQ(file.page_count(), std::size_t{pdf.page_count()});
        CHECK_EQ(pdf.cuts().size() + 1, std::size_t{pdf.page_count()}); // one table of contents page
        std::size_t first = 99, widepart = 99, last = 99, rows = 0, heads = 0, landscape = 0;
        const auto total = "(" + std::to_string(file.page_count()) + ")";
        for (std::size_t i = 0; i < file.page_count(); ++i) {
            const auto text = page_content(file, i);
            const bool turned = page_width(file, i) > 800;
            if (turned) ++landscape;
            const bool contents = i == 1; // the table of contents names them too
            if (!contents && contains(text, "(Firstpart)")) first = i;
            if (!contents && contains(text, "(Widepart)")) widepart = i;
            if (!contents && contains(text, "(Lastpart)")) last = i;
            if (contains(text, "(Row)")) {
                ++rows;
                CHECK(turned); // the table's pages are landscape
            }
            heads += count(text, "(HeadCell)");
            if (contains(text, "(Row)")) CHECK_MSG(contains(text, "0.8 0 0 rg"), "page " + std::to_string(i + 1)); // the header's background too
            CHECK_MSG(contains(text, "(Footword)") && contains(text, total), "page " + std::to_string(i + 1)); // every page's footer, the right total
        }
        CHECK_EQ(first, std::size_t{0});
        CHECK(page_width(file, 0) < 600 && page_width(file, 1) < 600); // the first page and the contents portrait
        CHECK_EQ(widepart, std::size_t{2});                              // a run starts a page
        CHECK(rows >= 2 && heads == rows);                               // its header rows on each of its pages
        CHECK_EQ(landscape, rows);
        CHECK(last == widepart + rows && page_width(file, last) < 600);  // portrait again after it
        const auto toc = page_content(file, 1);
        CHECK(contains(toc, "(" + std::to_string(widepart + 1) + ")") && contains(toc, "(" + std::to_string(last + 1) + ")"));
        CHECK_EQ(count(read(path), "/Subtype /Link"), std::size_t{4}); // three entries, and the link to #wide
        const auto outlines = file.resolve(file.catalog().at("Outlines")).as<sc::pdflite::dictionary>();
        CHECK(outlines.contains("First"));
        CHECK_THROWS_AS((sc::html2pdf::converter{std::vector<sc::html2pdf::run>{}, settings}), std::invalid_argument);
    }

    SECTION("A long table's pages start at a row's top, its padding with it (not at its text)");
    {
        std::string html = "<table><thead><tr><th>HeadCell</th></tr></thead><tbody>";
        for (int i = 0; i < 120; ++i) html += "<tr><td>Row " + std::to_string(i) + "</td></tr>";
        html += "</tbody></table>";
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.css = "table { border-collapse: collapse } th, td { padding: 6pt 4pt; border-bottom: 0.5pt solid #000 }";
        const sc::html2pdf::converter pdf{html, settings};
        // The same laid out alone: where its rows start
        auto options = settings.html;
        options.builtin_fonts = true;
        options.css = settings.css;
        sc::litehtml::html alone{html, options};
        const double width = (595.2756 - (settings.margins.left + settings.margins.right) * 72 / 25.4) / 0.75;
        alone.layout(width);
        std::vector<double> tops;
        for (const auto &row: alone.select("tr")) tops.push_back(row.box().top());
        CHECK(pdf.cuts().size() >= 3);
        for (std::size_t i = 1; i < pdf.cuts().size(); ++i) {
            const double top = pdf.cuts()[i].top;
            CHECK_MSG(std::ranges::any_of(tops, [&](const double row) { return std::abs(row - top) < 0.6; }), "page " + std::to_string(i + 1) + " starts at " + std::to_string(top));
        }
    }

    SECTION("A heading, a short paragraph, then a page break: all three on one page, no blank page");
    {
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.keep_with_next = "h2";
        const sc::html2pdf::converter pdf{"<h2>Headword</h2><p>Short.</p><div style='page-break-before: always'></div><p>Nextword</p>", settings};
        const auto path = directory / "heading-break.pdf";
        pdf.save(path);
        const sc::pdflite::reader file{path};
        CHECK_EQ(file.page_count(), std::size_t{2});
        CHECK(contains(page_content(file, 0), "(Headword)") && contains(page_content(file, 1), "(Nextword)"));
    }

    SECTION("A heading kept with what follows it");
    {
        // Wherever the heading falls, with keep_with_next it's on the page its paragraph starts.
        bool apart = false;
        for (int spacer = 960; spacer <= 1050; spacer += 3) { // the heading moved down to page 1's foot (about 1047 px high)
            const std::string html = "<div style='height: " + std::to_string(spacer) + "px'></div><h2>Headingword</h2><p>Afterword follows.</p>" +
                                     paragraphs(10, "Ipsum");
            const auto page_of = [&](const sc::html2pdf::options &settings, const std::string &text) {
                const auto path = directory / "keep.pdf";
                sc::html2pdf::converter{html, settings}.save(path);
                const sc::pdflite::reader file{path};
                for (std::size_t i = 0; i < file.page_count(); ++i)
                    if (contains(page_content(file, i), text)) return i;
                return std::size_t{99};
            };
            sc::html2pdf::options loose;
            loose.builtin_fonts = true;
            loose.margins.first_top = 10;
            sc::html2pdf::options kept = loose;
            kept.keep_with_next = "h2";
            if (page_of(loose, "(Headingword)") != page_of(loose, "(Afterword)")) apart = true;
            CHECK_EQ(page_of(kept, "(Headingword)"), page_of(kept, "(Afterword)"));
        }
        CHECK(apart); // some of them would have been left at a page's foot
    }

    SECTION("A long table's header rows on every page it goes on to");
    {
        std::string html = "<table><thead><tr><th>HeadCell</th><th>Amount</th></tr></thead><tbody>";
        for (int i = 0; i < 150; ++i) html += "<tr><td>Row " + std::to_string(i) + "</td><td>" + std::to_string(i * 10) + "</td></tr>";
        html += "</tbody></table><p>Under the table.</p>";
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.margins.first_top = 10;
        const auto pages_with = [&](const sc::html2pdf::options &given) {
            const auto path = directory / "table-headers.pdf";
            sc::html2pdf::converter{html, given}.save(path);
            const sc::pdflite::reader file{path};
            std::size_t heads = 0, rows = 0;
            for (std::size_t i = 0; i < file.page_count(); ++i) {
                const auto text = page_content(file, i);
                if (contains(text, "(Row)")) ++rows;
                heads += count(text, "(HeadCell)");
            }
            return std::pair{heads, rows};
        };
        const auto [heads, rows] = pages_with(settings);
        CHECK(rows >= 3);
        CHECK_EQ(heads, rows); // once on each page of rows
        settings.repeat_table_headers = false;
        CHECK_EQ(pages_with(settings).first, std::size_t{1});

        // A table ending at a page's foot: no header alone on the next page.
        settings.repeat_table_headers = true;
        settings.css = "table { border-collapse: collapse; margin: 4pt 0 8pt 0 } td { padding: 3pt 4pt; border-bottom: 0.5pt solid #000 }";
        bool alone = false;
        for (int spacer = 0; spacer <= 80; ++spacer) {
            std::string ending = "<div style='height: " + std::to_string(spacer) + "px'></div><table><thead><tr><th>HeadCell</th></tr></thead><tbody>";
            for (int i = 0; i < 48; ++i) ending += "<tr><td>Row " + std::to_string(i) + "</td></tr>";
            ending += "</tbody></table><p>Under the table.</p>";
            const auto path = directory / "table-end.pdf";
            sc::html2pdf::converter{ending, settings}.save(path);
            const sc::pdflite::reader file{path};
            for (std::size_t i = 0; i < file.page_count(); ++i) {
                const auto text = page_content(file, i);
                if (contains(text, "(HeadCell)") && !contains(text, "(Row)")) alone = true;
            }
        }
        CHECK(!alone);
    }

    SECTION("A table's header row moves with its first row; a heading kept with it moves too");
    {
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.margins.first_top = 10;
        settings.keep_with_next = "h2";
        settings.css = "table { border-collapse: collapse; margin: 4pt 0 8pt 0 } th, td { padding: 3pt 4pt } td { border-bottom: 0.5pt solid #000 }";
        bool alone = false, apart = false;
        for (int spacer = 940; spacer <= 1050; spacer += 2) { // the table's start moved over page 1's foot
            for (const bool heading: {false, true}) {
                std::string html = "<div style='height: " + std::to_string(spacer) + "px'></div>";
                if (heading) html += "<h2>Headingword</h2>";
                html += "<table><thead><tr><th>HeadCell</th><th>Amount</th></tr></thead><tbody>";
                for (int i = 0; i < 6; ++i) html += "<tr><td>Row " + std::to_string(i) + "</td><td>" + std::to_string(i) + "</td></tr>";
                html += "</tbody></table>";
                const auto path = directory / "header-with-row.pdf";
                sc::html2pdf::converter{html, settings}.save(path);
                const sc::pdflite::reader file{path};
                for (std::size_t i = 0; i < file.page_count(); ++i) {
                    const auto text = page_content(file, i);
                    if (contains(text, "(HeadCell)") && !contains(text, "(Row)")) alone = true;
                    if (heading && contains(text, "(Headingword)") && !contains(text, "(HeadCell)")) apart = true;
                }
            }
        }
        CHECK(!alone);
        CHECK(!apart);
    }

    SECTION("Columns sized by <colgroup>: its widths, no extra row");
    {
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.margins.first_top.reset();
        settings.css = "body { margin: 0 }"; // the table the page's width
        const auto path = directory / "colgroup.pdf";
        sc::html2pdf::converter{"<table style='width: 100%; border-spacing: 0'><colgroup><col style='width: 12%'><col style='width: 88%'></colgroup>"
                                "<tr><td style='padding: 0'>Codeword</td><td style='padding: 0'>Textword</td></tr></table>",
                                settings}
            .save(path);
        sc::html2pdf::converter{"<table style='width: 100%; border-spacing: 0'>"
                                "<tr><td style='padding: 0; width: 12%'>Codeword</td><td style='padding: 0; width: 88%'>Textword</td></tr></table>",
                                settings}
            .save(directory / "widths.pdf");
        // Where a word is written: its text matrix's x and y (1 0 0 1 x y Tm before it).
        const auto at = [](const std::string &text, const std::string &word) {
            const auto end = text.rfind(" Tm", text.find("(" + word + ") Tj"));
            const auto start = text.rfind("1 0 0 1 ", end) + 8;
            std::istringstream numbers{text.substr(start, end - start)};
            std::pair<double, double> out{-1, -1};
            numbers >> out.first >> out.second;
            return out;
        };
        const auto text = page_content(sc::pdflite::reader{path}, 0), cells = page_content(sc::pdflite::reader{directory / "widths.pdf"}, 0);
        const double width = 595.2756 - (settings.margins.left + settings.margins.right) * 72 / 25.4;
        const auto code = at(text, "Codeword"), words = at(text, "Textword");
        CHECK_LT(std::abs(words.first - code.first - 0.12 * width), 1.0); // the first column 12% wide
        CHECK_EQ(code.second, words.second);
        CHECK_EQ(code, at(cells, "Codeword")); // where the widths on the cells put them: no empty row above
        CHECK_EQ(words, at(cells, "Textword"));
    }

    SECTION("One SVG shown many times is written once");
    {
        // A background of many small shapes on every box of a page of disks: the file holds it once
        // (a form), whatever the number of boxes.
        std::string svg = "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='200'><circle cx='100' cy='100' r='98' fill='#cde'/>"
                          "<text x='100' y='30' font-size='12' text-anchor='middle'>Made up</text>";
        for (int i = 0; i < 400; ++i)
            svg += "<line x1='" + std::to_string(10 + (i * 37) % 180) + "' y1='" + std::to_string(10 + (i * 53) % 180) + "' x2='" +
                   std::to_string(10 + (i * 71) % 180) + "' y2='" + std::to_string(10 + (i * 29) % 180) + "' stroke='#246' stroke-width='0.5'/>";
        svg += "</svg>";
        sc::html2pdf::options settings;
        settings.css = ".d{width:40mm;height:40mm;display:inline-block;margin:2mm;background:url(data:image/svg+xml;base64," + sc::base64::encode(svg) +
                       ") no-repeat;background-size:40mm 40mm}";
        const auto boxes = [&](const int many) {
            std::string html;
            for (int i = 0; i < many; ++i) html += "<div class=d>Disk " + std::to_string(i + 1) + "</div>";
            return html;
        };
        const auto one = directory / "svg-one.pdf", many = directory / "svg-many.pdf";
        sc::html2pdf::converter{boxes(1), settings}.save(one);
        sc::html2pdf::converter lots{boxes(120), settings};
        lots.save(many);
        CHECK_LT(1u, lots.page_count());
        const auto file = read(many);
        std::size_t forms = 0;
        for (auto at = file.find("/Subtype /Form"); at != std::string::npos; at = file.find("/Subtype /Form", at + 1)) ++forms;
        CHECK_EQ(forms, std::size_t{1});
        // 120 boxes cost their labels and placements, not 120 copies of the picture.
        CHECK_LT(std::filesystem::file_size(many), 3 * std::filesystem::file_size(one));
    }

    SECTION("Gradients as PDF shadings: CSS linear and radial ones, and an SVG's radialGradient");
    {
        const std::string svg = "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='100'><defs><radialGradient id='g'>"
                                "<stop offset='0' stop-color='white'/><stop offset='1' stop-color='#036'/></radialGradient></defs>"
                                "<circle cx='50' cy='50' r='48' fill='url(#g)'/></svg>";
        const auto path = directory / "gradients.pdf";
        sc::html2pdf::converter{"<div style='height:30mm;background:linear-gradient(to right, red, blue)'></div>"
                                "<div style='height:30mm;background:radial-gradient(circle, white, green)'></div>"
                                "<img style='width:30mm' src='data:image/svg+xml;base64," + sc::base64::encode(svg) + "'>"}
            .save(path);
        const auto file = read(path);
        std::size_t axial = 0, radial = 0;
        for (auto at = file.find("/ShadingType 2"); at != std::string::npos; at = file.find("/ShadingType 2", at + 1)) ++axial;
        for (auto at = file.find("/ShadingType 3"); at != std::string::npos; at = file.find("/ShadingType 3", at + 1)) ++radial;
        CHECK_EQ(axial, std::size_t{1});
        CHECK_EQ(radial, std::size_t{2}); // the CSS one and the SVG's
    }

    SECTION("Many tables over many pages: each row once and in order, headers repeated, links kept");
    {
        // A made-up schedule, in the shape that was slow: tables of items one after the other, their
        // header rows shown again on every page they run onto, and links down to the last ones.
        sc::html2pdf::options settings;
        settings.builtin_fonts = true;
        settings.css = "table { width: 100%; border-collapse: collapse } th { background: #ddd } td, th { border: 0.5pt solid #999; padding: 2pt }";
        std::string html = "<p>";
        for (int t = 0; t < 30; t += 7) html += "<a href='#part" + std::to_string(t) + "'>to part " + std::to_string(t) + "</a> ";
        html += "</p>";
        int rows = 0;
        for (int t = 0; t < 30; ++t) {
            html += "<h3 id='part" + std::to_string(t) + "'>Part " + std::to_string(t) + "</h3><table><thead><tr><th>Headitem</th><th>Amount</th></tr></thead><tbody>";
            for (int r = 0; r < 12 + (t * 7) % 23; ++r, ++rows)
                html += "<tr><td>Row" + std::to_string(rows) + "</td><td>" + std::to_string(r * 100) + "</td></tr>";
            html += "</tbody></table>";
        }
        const sc::html2pdf::converter pdf{html, settings};
        const auto path = directory / "tables.pdf";
        pdf.save(path);
        const sc::pdflite::reader file{path};
        CHECK_LT(10u, pdf.page_count());
        CHECK_EQ(pdf.cuts().size(), std::size_t{pdf.page_count()});
        std::vector<int> seen(static_cast<std::size_t>(rows), 0);
        int last = -1;
        bool in_order = true, headed = true;
        for (std::size_t i = 0; i < file.page_count(); ++i) {
            const auto text = page_content(file, i);
            bool any = false;
            for (int r = 0; r < rows; ++r)
                if (contains(text, "(Row" + std::to_string(r) + ")")) {
                    ++seen[static_cast<std::size_t>(r)];
                    in_order = in_order && r > last;
                    last = r;
                    any = true;
                }
            if (any && !contains(text, "(Headitem)")) headed = false; // every page with rows has a header
        }
        CHECK(std::ranges::all_of(seen, [](const int n) { return n == 1; }));
        CHECK(in_order);
        CHECK(headed);
        CHECK_EQ(count(read(path), "/Subtype /Link"), std::size_t{5});
    }

    SECTION("Mistakes");
    {
        sc::html2pdf::options settings;
        settings.margins.left = 150;
        settings.margins.right = 150;
        CHECK_THROWS_AS(sc::html2pdf::converter("<p>x</p>", settings), std::invalid_argument);
        CHECK_THROWS_AS(sc::html2pdf::converter{"<p>x</p>"}.save(directory / "no-such-directory" / "x.pdf"), std::runtime_error);
    }

    std::filesystem::remove_all(directory);
    TEST_SUMMARY();
}
