#include <sc/html2pdf/html2pdf.h>

#include <sc/pdflite/document.h>
#include <sc/pdflite/writer.h>
#include <sc/xml/style.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>
#include <variant>

#include <unistd.h>

namespace sc {
    namespace {
        constexpr double points_per_px = 0.75;

        double points(const double mm) { return mm * 72 / 25.4; }

        // The markers are invisible: they only mark where sections start.
        const std::string marker_css = " section, subsection, subtitle { display: block; max-height: 0; overflow: hidden; color: transparent; }";
        const std::string first_page_css = " #POHead { display: none; } #FakeHeaders { display: none; }";
        const std::string other_page_css = " #P1Head { display: none; }";

        void replace_all(std::string &text, const std::string_view from, const std::string_view to) {
            for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
        }

        bool styled(const xml::style &style, const std::string_view property, const std::initializer_list<std::string_view> values) {
            const auto value = style.value(property);
            return value && std::ranges::any_of(values, [&](const std::string_view wanted) { return *value == wanted; });
        }

        rect bounds_of(const graphics::drawing::item &item) {
            return std::visit([](const auto &thing) { return thing.bounds(); }, item);
        }

        // Text and images are cut between, never through.
        bool atomic(const graphics::drawing::item &item) { return !std::holds_alternative<graphics::drawable>(item); }

        // So are boxes (backgrounds, borders, a vector image's shapes) that fit on a page, unless
        // they may be split.
        bool whole(const graphics::drawing::item &item, const rect &box, const bool split_boxes, const double page) {
            if (atomic(item)) return true;
            return !split_boxes && box.height() <= page;
        }

        // What a page may not be cut through, and how far past a cut it may reach (reach_of()).
        struct kept {
            double top, bottom, reach = 1.0;
        };

        // How far an item may reach past a cut and stay on its page: a line of text its descender
        // (below its line box when the line height is tight: no reason to move the line to the
        // next page), a box a pixel (litehtml rounds boxes to whole pixels, so a table row's border
        // box can reach a fraction past where the next element starts).
        double reach_of(const graphics::drawing::item &item, const rect &box) {
            if (std::holds_alternative<graphics::label>(item)) return 0.3 * box.height();
            return 1.0;
        }

        // A recorded item's bounds and reach, measured once rather than for every page (text is
        // measured in its font, which is most of the time a long document takes otherwise).
        struct measured {
            rect box;
            double reach;
        };

        std::vector<measured> measured_of(const graphics::drawing &picture) {
            std::vector<measured> out;
            out.reserve(picture.items().size());
            for (const auto &item: picture.items()) {
                const rect box = bounds_of(item);
                out.push_back({box, reach_of(item, box)});
            }
            return out;
        }

        // A section, subsection or subtitle: where it is, and the text it stands for.
        struct marker {
            std::string tag;
            std::string text;  // its alt, else its text: the table of contents' and outline's entry
            std::string image; // its text when that's an image's path (logo.png): what #tag# shows
            double top;
        };

        // Whether text is an image's path or URL: one word ending in .png, .jpg, .jpeg, .gif or .svg.
        bool image_path(const std::string_view text) {
            if (text.empty() || std::ranges::any_of(text, [](const char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; })) return false;
            std::string lower{text};
            for (auto &c: lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return std::ranges::any_of(std::initializer_list<std::string_view>{".png", ".jpg", ".jpeg", ".gif", ".svg"},
                                       [&](const std::string_view end) { return lower.ends_with(end); });
        }

        std::string trimmed(const std::string_view text) {
            const auto start = text.find_first_not_of(" \t\r\n");
            if (start == std::string_view::npos) return {};
            return std::string{text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1)};
        }

        // text as HTML: its markup characters escaped.
        std::string html_text(const std::string_view text) {
            std::string out;
            for (const char c: text) {
                if (c == '&') out += "&amp;";
                else if (c == '<') out += "&lt;";
                else if (c == '>') out += "&gt;";
                else out += c;
            }
            return out;
        }

        // text for an HTML attribute's value in double quotes.
        std::string attribute_text(const std::string_view text) {
            std::string out;
            for (const char c: text) {
                if (c == '&') out += "&amp;";
                else if (c == '"') out += "&quot;";
                else if (c == '<') out += "&lt;";
                else out += c;
            }
            return out;
        }
    }

    struct html2pdf::converter::impl {
        options settings;
        std::function<void()> check; // called now and then; throws to stop

        void checked() const {
            if (check) check();
        }

        // A page's shape: its size (points), the content's width (px), and the header's and
        // footer's heights laid out at that width (px). One for each orientation in use.
        struct shape {
            graphics::orientation turned;
            double page_width = 0, page_height = 0;
            double width = 0;
            double header_first = 0, header_other = 0, footer = 0;
        };
        std::map<graphics::orientation, shape> shapes;

        // The table of contents' headings (toc_headings), in order.
        struct heading {
            int level;
            std::string text, id;
            double top;
            double inside; // a point inside its first line: the page it's on is the one that shows its text
        };

        // Tables with header rows (repeat_table_headers): the table's and its <thead>'s extent.
        struct header_band {
            double table_top, table_bottom, head_top, head_bottom;
            double last_text; // the top of its last line of text or image: a page starting below it has none of its rows
        };

        // A run of the content laid out at its pages' width (a landscape run wider), starting a page.
        struct flow {
            const shape *form = nullptr;
            std::optional<litehtml::html> content;
            graphics::drawing recorded;
            std::vector<measured> recorded_sizes;
            std::vector<cut> cuts;
            std::vector<marker> markers;
            std::vector<heading> headings;
            std::vector<header_band> bands;
            // For each of its pages (cut), the height its repeated header rows take at its top (px), and
            // which band they're from.
            std::vector<double> leads;
            std::vector<std::size_t> lead_bands;
            // A table's header rows kept with its first body row (never alone at a page's foot), and each row kept whole.
            std::vector<kept> header_keeps;
            std::size_t first = 0; // its first page among the content's pages, from 0

            [[nodiscard]] double lead_of(const std::size_t i) const { return i < leads.size() ? leads[i] : 0; }
        };
        std::vector<flow> flows;
        std::vector<cut> all_cuts; // every flow's, in order (cuts())

        // The table of contents, when there's one, in the options' orientation.
        std::optional<litehtml::html> toc;
        graphics::drawing toc_recorded;
        std::vector<measured> toc_sizes;
        std::vector<cut> toc_cuts;
        unsigned toc_start = 0; // the page it starts on; 0 for none

        [[nodiscard]] const shape &main_shape() const { return shapes.at(settings.turned); }

        [[nodiscard]] double margin_top(const unsigned page) const {
            return points(page == 1 && settings.margins.first_top ? *settings.margins.first_top : settings.margins.top);
        }

        [[nodiscard]] static double header_height(const unsigned page, const shape &form) {
            return (page == 1 ? form.header_first : form.header_other) * points_per_px;
        }

        // Where the content goes on a page of a shape, in points.
        [[nodiscard]] rect content_area(const unsigned page, const shape &form) const {
            const double top = margin_top(page) + header_height(page, form);
            const double bottom = form.page_height - points(settings.margins.bottom) - form.footer * points_per_px;
            return {points(settings.margins.left), top, form.width * points_per_px, std::max(1.0, bottom - top)};
        }

        [[nodiscard]] unsigned toc_count() const { return static_cast<unsigned>(toc_cuts.size()); }

        [[nodiscard]] std::size_t content_count() const { return flows.empty() ? 0 : flows.back().first + flows.back().cuts.size(); }

        // The page content page i (from 0, every flow's counted) lands on, the table of contents' pages counted.
        [[nodiscard]] unsigned page_of_content(const std::size_t i) const {
            const auto page = static_cast<unsigned>(i + 1);
            return toc_start && page >= toc_start ? page + toc_count() : page;
        }

        [[nodiscard]] unsigned page_of(const flow &f, const std::size_t i) const { return page_of_content(f.first + i); }

        [[nodiscard]] unsigned page_of_toc(const std::size_t i) const { return static_cast<unsigned>(toc_start + i); }

        [[nodiscard]] unsigned page_count() const { return static_cast<unsigned>(content_count()) + toc_count(); }

        // A page's shape: its flow's, or the table of contents' (the options').
        [[nodiscard]] const shape &shape_of(const unsigned page) const {
            if (toc_start && page >= toc_start && page < toc_start + toc_count()) return main_shape();
            const std::size_t i = page - 1 - (toc_start && page >= toc_start ? toc_count() : 0);
            for (const auto &f: flows)
                if (i < f.first + f.cuts.size()) return *f.form;
            return main_shape();
        }

        // The content page holding y (px), from 0.
        [[nodiscard]] static std::size_t cut_at(const std::vector<cut> &pages, const double y) {
            // The pages run down the document, their bottoms rising: the first one y is above the bottom of.
            const auto found = std::ranges::partition_point(pages, [&](const cut &page) { return !(y < page.bottom - 1e-6); });
            if (found != pages.end()) return static_cast<std::size_t>(found - pages.begin());
            return pages.empty() ? 0 : pages.size() - 1;
        }

        // The header band a page starting at start repeats (a table goes on past start, its header
        // rows above it), the innermost; none when it starts outside a table.
        [[nodiscard]] static std::optional<std::size_t> band_at(const std::vector<header_band> &bands, const double start) {
            std::optional<std::size_t> found;
            for (std::size_t i = 0; i < bands.size(); ++i) {
                const auto &band = bands[i];
                if (band.head_bottom <= start + 0.5 && start <= band.last_text + 0.5 && (!found || band.table_top >= bands[*found].table_top)) found = i;
            }
            return found;
        }

        // Cuts a recorded document into pages of a shape, its page i (from 0) landing on page_of(i):
        // each page ends at the next hard break, or else as low as it can without going through text,
        // an image or a box kept whole. With bands, a page starting inside a table leaves room for its
        // header rows (page_leads, page_bands).
        template<typename PageOf>
        std::vector<cut> paginate(const graphics::drawing &picture, const std::vector<measured> &sizes, const double total, std::vector<double> breaks,
                                  std::vector<kept> whole, const shape &form, PageOf page_of, const std::vector<header_band> *bands = nullptr,
                                  std::vector<double> *page_leads = nullptr, std::vector<std::size_t> *page_bands = nullptr) const {
            const auto height = [&](const std::size_t i) { return content_area(page_of(i), form).height() / points_per_px; };
            const double tallest = std::max(height(0), height(1)); // a box taller than a page is cut after all
            const auto &items = picture.items();
            for (std::size_t i = 0; i < items.size(); ++i)
                if (sc::whole(items[i], sizes[i].box, settings.split_boxes, tallest))
                    whole.push_back({sizes[i].box.top(), sizes[i].box.bottom(), sizes[i].reach});
            std::ranges::sort(breaks);
            // By top, so each page looks only at what starts on it (which moves a page's end doesn't
            // depend on the order: the end settles on the lowest top that nothing crosses).
            std::ranges::sort(whole, {}, &kept::top);
            const auto starting_from = [&](const double y) { // the first box whose top is at y or below
                return std::ranges::partition_point(whole, [&](const kept &box) { return box.top < y; });
            };
            const auto starting_below = [&](const double y) { // the first box whose top is below y
                return std::ranges::partition_point(whole, [&](const kept &box) { return box.top <= y; });
            };
            std::vector<cut> out;
            if (page_leads) page_leads->clear();
            if (page_bands) page_bands->clear();
            double start = 0;
            for (unsigned page = 0; start < total - 0.5; ++page) {
                // Room for a table's header rows repeated at the top, when the page starts inside it.
                double lead = 0;
                std::size_t band = 0;
                if (bands && settings.repeat_table_headers) {
                    if (const auto found = band_at(*bands, start)) {
                        band = *found;
                        lead = (*bands)[band].head_bottom - (*bands)[band].head_top;
                        if (lead > height(page) / 2) lead = 0; // a header that big isn't repeated
                    }
                }
                if (page_leads) page_leads->push_back(lead);
                if (page_bands) page_bands->push_back(band);
                // At the next hard break, unless there's nothing above it on the page.
                double hard = start + height(page) - lead;
                bool at_break = false;
                const auto first_on_page = starting_from(start - 0.01);
                for (auto at = std::ranges::upper_bound(breaks, start + 0.5); at != breaks.end() && *at < hard; ++at)
                    if (first_on_page != whole.end() && first_on_page->top < *at) {
                        hard = *at;
                        at_break = true;
                        break;
                    }
                // Ending at a hard break, nothing moves: what follows starts the next page anyway (a heading kept
                // with the next lines, a short paragraph and then a break, stays with that paragraph).
                double end = hard;
                const auto first_below = starting_below(start + 0.5);
                for (bool moved = !at_break; moved;) {
                    moved = false;
                    for (auto box = first_below; box != whole.end() && box->top < end; ++box)
                        if (box->bottom > end + box->reach) {
                            end = box->top;
                            moved = true;
                            break;
                        }
                }
                if (end <= start + 0.5) end = hard; // what won't fit on any page is cut after all
                out.push_back({start, std::min(end, total)});
                start = end;
            }
            if (out.empty()) out.push_back({0, total});
            return out;
        }

        // The tops of what starts a page, and the boxes kept whole, in a document.
        static std::pair<std::vector<double>, std::vector<kept> > breaks_of(const litehtml::html &document, const std::string &keep_with_next = {}) {
            std::vector<double> breaks;
            std::vector<kept> whole;
            for (const auto &element: document.select("section, [style]")) {
                const xml::style style{element.attribute("style").value_or("")};
                const rect box = element.box();
                if (element.name() == "section" || styled(style, "page-break-before", {"always", "page"}) ||
                    styled(style, "break-before", {"page", "always"}))
                    breaks.push_back(box.top());
                if (styled(style, "page-break-after", {"always", "page"}) || styled(style, "break-after", {"page", "always"}))
                    breaks.push_back(box.bottom());
                if (styled(style, "page-break-inside", {"avoid"}) || styled(style, "break-inside", {"avoid", "avoid-page"}))
                    whole.push_back({box.top(), box.bottom()});
            }
            // Kept with about two lines of what follows (36 px: two lines of 10 pt text).
            if (!keep_with_next.empty())
                for (const auto &element: document.select(keep_with_next)) {
                    const rect box = element.box();
                    whole.push_back({box.top(), box.bottom() + 36});
                }
            return {breaks, whole};
        }

        static double total_of(const litehtml::html &document, const graphics::drawing &picture) {
            return std::max(document.height(), picture.empty() ? 0.0 : picture.bounds().bottom());
        }

        // Every flow cut into pages, one after the other.
        void paginate_content() {
            std::size_t first = 0;
            all_cuts.clear();
            for (auto &f: flows) {
                f.first = first;
                auto [breaks, whole] = breaks_of(*f.content, settings.keep_with_next);
                whole.insert(whole.end(), f.header_keeps.begin(), f.header_keeps.end());
                const double total = total_of(*f.content, f.recorded);
                f.cuts = paginate(f.recorded, f.recorded_sizes, total, breaks, whole, *f.form, [&](const std::size_t i) { return page_of_content(first + i); },
                                  &f.bands, &f.leads, &f.lead_bands);
                first += f.cuts.size();
                all_cuts.insert(all_cuts.end(), f.cuts.begin(), f.cuts.end());
            }
        }

        // What #tag# shows on a page, from the first marker on the latest page up to it that has
        // one: its image when its text is an image's path (whatever its alt), else its text.
        [[nodiscard]] std::string variable(const std::string &tag, const unsigned page) const {
            const marker *found = nullptr;
            unsigned found_on = 0;
            for (const auto &f: flows)
                for (const auto &each: f.markers) {
                    if (each.tag != tag) continue;
                    const unsigned on = page_of(f, cut_at(f.cuts, each.top));
                    if (on > page) goto done;
                    if (on != found_on) {
                        found = &each;
                        found_on = on;
                    }
                }
        done:
            if (!found) return {};
            // As wide as the place it's in at most; the caller's CSS may size it further (img.section-image).
            if (!found->image.empty())
                return "<img class=\"section-image\" src=\"" + attribute_text(found->image) + "\" style=\"max-width: 100%\" />";
            return found->text;
        }

        [[nodiscard]] std::string filled(std::string html, const unsigned page) const { return filled(std::move(html), page, std::to_string(page)); }

        // The same, #Page# as number (a placeholder, for a layout used again: part_for()).
        [[nodiscard]] std::string filled(std::string html, const unsigned page, const std::string &number) const {
            replace_all(html, "#Page#", number);
            replace_all(html, "#ToPage#", std::to_string(page_count()));
            for (const std::string tag: {"section", "subsection", "subtitle"}) {
                const std::string name = "#" + tag + "#";
                if (html.find(name) == std::string::npos) continue;
                replace_all(html, name, variable(tag, page));
            }
            return html;
        }

        [[nodiscard]] litehtml::html header_or_footer(const std::string &html, const unsigned page, const shape &form) const {
            return laid_out(filled(html, page), page, form);
        }

        // HTML filled in for a page, as a header or footer laid out at its shape's width.
        [[nodiscard]] litehtml::html laid_out(const std::string &text, const unsigned page, const shape &form) const {
            auto options = settings.html;
            options.css = settings.css + (page == 1 ? first_page_css : other_page_css);
            litehtml::html document{text, options};
            document.layout(form.width);
            return document;
        }

        // A header or footer laid out once and drawn on every page that shows the same: the same
        // #section#, #subsection# and #subtitle#, a page number of the same length, the first
        // page's or the others' CSS, and the same width. Laying it out again for every page was most
        // of save()'s time (a 34 kB stylesheet parsed twice a page). The page number is laid out as a
        // placeholder of as many digits and put in the drawing afterwards: the same width when the
        // font's digits all are (most fonts', and the built-in fonts'). Where that can't be relied on,
        // it isn't reused.
        struct part {
            std::optional<litehtml::html> document;
            graphics::drawing picture;
            std::string placeholder; // what stands for the page number in its words; empty: none
            bool reusable = false;
        };

        // The digit text doesn't show (outside tags and entities), to stand for the page number;
        // '0' when every digit shows (and the count in part_for() then decides).
        static char unused_digit(const std::string_view html) {
            bool used[10] = {};
            bool in_tag = false, in_entity = false;
            for (const char c: html) {
                if (in_tag) {
                    in_tag = c != '>';
                } else if (in_entity) {
                    in_entity = c != ';' && !std::isspace(static_cast<unsigned char>(c));
                } else if (c == '<') {
                    in_tag = true;
                } else if (c == '&') {
                    in_entity = true;
                } else if (c >= '0' && c <= '9') {
                    used[c - '0'] = true;
                }
            }
            for (int d = 0; d < 10; ++d)
                if (!used[d]) return static_cast<char>('0' + d);
            return '0';
        }

        static std::size_t occurrences(const std::string_view text, const std::string_view of) {
            std::size_t count = 0;
            for (auto at = text.find(of); at != std::string_view::npos; at = text.find(of, at + of.size())) ++count;
            return count;
        }

        // Whether a font's digits are all as wide (so any number of a length lays out the same).
        bool tabular(const sc::graphics::font &font) const {
            if (settings.builtin_fonts) return true; // the built-in fonts' digits are (Adobe's metrics)
            const double zero = font.width("0");
            for (const char *digit: {"1", "2", "3", "4", "5", "6", "7", "8", "9"})
                if (std::abs(font.width(digit) - zero) > 1e-6) return false;
            return true;
        }

        // The header or footer html for a page: its drawing (in px, from its top left), and the
        // document (for its links), from parts when laid out before.
        std::pair<graphics::drawing, const litehtml::html *> part_for(std::map<std::string, part> &parts, const std::string &html, const unsigned page,
                                                                      const shape &form, std::optional<litehtml::html> &alone) const {
            const std::string number = std::to_string(page);
            const auto pages_in = occurrences(html, "#Page#");
            // #Page# marked first (a control character no HTML has), then made the placeholder.
            const std::string mark(number.size(), '\x01');
            std::string with_placeholder = filled(html, page, mark);
            const char digit = unused_digit(with_placeholder);
            const std::string placeholder(number.size(), digit);
            replace_all(with_placeholder, mark, placeholder);
            const std::string key = std::string{page == 1 ? "1" : "n"} + (form.turned == graphics::orientation::landscape ? "l:" : "p:") + with_placeholder;
            auto [found, made] = parts.try_emplace(key);
            part &each = found->second;
            if (made) {
                each.document.emplace(laid_out(with_placeholder, page, form));
                each.picture = each.document->drawing();
                each.placeholder = pages_in ? placeholder : std::string{};
                // Reused only when the placeholder is found as often as #Page# is in the html, and
                // only in words of fonts whose digits are all as wide.
                std::size_t seen = 0;
                bool fits = true;
                for (const auto &item: each.picture.items()) {
                    if (const auto *words = std::get_if<graphics::label>(&item); words && pages_in) {
                        const auto here = occurrences(words->text.content, placeholder);
                        seen += here;
                        if (here && !tabular(words->text.font)) fits = false;
                    }
                }
                each.reusable = fits && seen == pages_in;
            }
            if (!each.reusable) {
                alone.emplace(laid_out(filled(html, page), page, form));
                return {alone->drawing(), &*alone};
            }
            graphics::drawing out = each.picture;
            if (!each.placeholder.empty()) {
                graphics::drawing numbered;
                for (auto item: out.items()) {
                    if (auto *words = std::get_if<graphics::label>(&item)) replace_all(words->text.content, each.placeholder, number);
                    numbered.add(std::move(item));
                }
                numbered.page(out.page());
                out = std::move(numbered);
            }
            return {std::move(out), &*each.document};
        }

        [[nodiscard]] std::string toc_html() const {
            std::string out = "<div class=\"toc\"><h1 class=\"title\">" + settings.toc_title + "</h1>";
            if (!settings.toc_headings.empty()) {
                for (const auto &f: flows)
                    for (const auto &each: f.headings) {
                        const auto page = std::to_string(page_of(f, cut_at(f.cuts, each.inside)));
                        const std::string href = each.id.empty() ? "#page=" + page : "#" + attribute_text(each.id);
                        out += "<p class=\"toc-h" + std::to_string(each.level) + "\"><span class=\"toc-page\" style=\"float: right\">" + page +
                               "</span><a href=\"" + href + "\">" + html_text(each.text) + "</a></p>";
                    }
                return out + "</div>";
            }
            for (const auto &f: flows)
                for (const auto &each: f.markers) {
                    if (each.tag == "subtitle") {
                        out += "<h2>" + each.text + "</h2>";
                    } else if (each.tag == "section") {
                        const auto page = std::to_string(page_of(f, cut_at(f.cuts, each.top)));
                        out += "<p><a href=\"#page=" + page + "\">" + each.text + "</a><span style=\"float: right\">Page " + page + "</span></p>";
                    }
                }
            return out + "</div>";
        }

        void paginate_toc() {
            auto options = settings.html;
            options.css = settings.css + marker_css;
            toc.emplace(toc_html(), options);
            toc->layout(main_shape().width);
            toc_recorded = toc->drawing();
            toc_sizes = measured_of(toc_recorded);
            const auto [breaks, whole] = breaks_of(*toc);
            toc_cuts = paginate(toc_recorded, toc_sizes, total_of(*toc, toc_recorded), breaks, whole, main_shape(),
                                [&](const std::size_t i) { return page_of_toc(i); });
        }

        // A page shape for an orientation: its size, the content's width, the header's and footer's heights.
        const shape &shape_for(const graphics::orientation turned) {
            if (const auto found = shapes.find(turned); found != shapes.end()) return found->second;
            shape form{turned};
            const auto page = page_dimensions(settings.size, turned);
            form.page_width = page.width();
            form.page_height = page.height();
            form.width = (form.page_width - points(settings.margins.left) - points(settings.margins.right)) / points_per_px;
            if (form.width <= 0) throw std::invalid_argument("sc::html2pdf: the margins leave no room for the content");
            // The header's and footer's heights, before their variables are known.
            if (!settings.header.empty()) {
                form.header_first = header_or_footer(settings.header, 1, form).height();
                form.header_other = header_or_footer(settings.header, 2, form).height();
            }
            if (!settings.footer.empty()) form.footer = header_or_footer(settings.footer, 1, form).height();
            return shapes.emplace(turned, form).first->second;
        }

        // A run laid out at its shape's width: its drawing, markers, headings and tables' header rows.
        void lay_out(flow &f, const std::string_view html) {
            auto options = settings.html;
            options.css = settings.css + marker_css;
            checked();
            f.content.emplace(html, options);
            checked();
            f.content->layout(f.form->width);
            checked();
            f.recorded = f.content->drawing();
            f.recorded_sizes = measured_of(f.recorded);
            checked();
            for (const auto &element: f.content->select("section, subsection, subtitle")) {
                const auto own = trimmed(element.text());
                auto text = element.attribute("alt").value_or("");
                if (text.empty()) text = own;
                f.markers.push_back({element.name(), text, image_path(own) ? own : std::string{}, element.box().top()});
            }
            if (!settings.toc_headings.empty()) {
                for (const auto &element: f.content->select(settings.toc_headings)) {
                    const auto tag = element.name();
                    const int level = tag.size() == 2 && (tag[0] == 'h' || tag[0] == 'H') && tag[1] >= '1' && tag[1] <= '6' ? tag[1] - '0' : 1;
                    const rect box = element.box();
                    f.headings.push_back({level, trimmed(element.text()), element.attribute("id").value_or(""), box.top(), box.top() + std::min(box.height(), 30.0) / 2});
                }
                std::ranges::stable_sort(f.headings, {}, &heading::top);
            }
            const auto tables = f.content->select("table");
            const auto rows = f.content->select("tr");
            // A table row that fits on a page stays whole, as browsers print it: a page starts at its top, its
            // cells' padding with it, not at its text (under a repeated header that left the text touching it).
            for (const auto &row: rows)
                if (const rect r = row.box(); r.height() > 0) f.header_keeps.push_back({r.top(), r.bottom()});
            for (const auto &head: f.content->select("thead")) {
                const rect h = head.box();
                if (h.height() <= 0) continue;
                std::optional<rect> table;
                for (const auto &each: tables) {
                    const rect t = each.box();
                    if (t.top() <= h.top() + 0.5 && t.bottom() >= h.bottom() - 0.5 && (!table || t.top() >= table->top())) table = t;
                }
                if (!table) continue;
                // The header and the first body row stay on one page (a heading kept with the
                // table reaches into the header, so the three move together).
                std::optional<rect> first;
                for (const auto &row: rows) {
                    const rect r = row.box();
                    if (r.top() >= h.bottom() - 0.5 && r.bottom() <= table->bottom() + 0.5 && r.left() >= table->left() - 0.5 &&
                        r.right() <= table->right() + 0.5 && r.height() > 0 && (!first || r.top() < first->top()))
                        first = r;
                }
                if (first) f.header_keeps.push_back({h.top(), first->bottom()});
                // Its rows' last text (or image), so a page that starts after them doesn't repeat the header.
                double last_text = -1;
                for (std::size_t k = 0; k < f.recorded.items().size(); ++k) {
                    const rect &box = f.recorded_sizes[k].box;
                    if (atomic(f.recorded.items()[k]) && box.top() >= h.bottom() - 0.5 && box.bottom() <= table->bottom() + 0.5 &&
                        box.left() >= table->left() - 0.5 && box.right() <= table->right() + 0.5)
                        last_text = std::max(last_text, box.top());
                }
                if (last_text >= 0) f.bands.push_back({table->top(), table->bottom(), h.top(), h.bottom(), last_text});
            }
        }

        impl(const std::vector<run> &runs, options given, std::function<void()> checking) : settings(std::move(given)), check(std::move(checking)) {
            checked();
            if (runs.empty()) throw std::invalid_argument("sc::html2pdf: no content");
            settings.html.builtin_fonts = settings.builtin_fonts;
            if (!settings.html.images) settings.html.images.emplace(); // the header and footer, laid out for every page, read their images once
            shape_for(settings.turned);
            flows.resize(runs.size());
            for (std::size_t r = 0; r < runs.size(); ++r) {
                flows[r].form = &shape_for(runs[r].turned);
                lay_out(flows[r], runs[r].html);
            }

            // The table of contents' length moves the pages after it, which its entries number:
            // laid out until it stays the same length.
            toc_start = settings.toc_page;
            paginate_content();
            if (toc_start) {
                toc_start = std::min<unsigned>(toc_start, static_cast<unsigned>(content_count()) + 1);
                for (int round = 0; round < 5; ++round) {
                    checked();
                    const auto before = toc_count();
                    paginate_toc();
                    paginate_content();
                    if (toc_count() == before) break;
                }
                paginate_toc(); // numbered by the final cuts
            }
        }

        // The part of a recorded document a page shows, placed on it and clipped to its area.
        // For each page of a document cut into pages, the items that may show on it (those
        // draw_part() looks at), in drawing order: each page looks at its own, not at the whole
        // document's (which made writing a long document take the square of its length).
        static std::vector<std::vector<std::size_t>> items_by_page(const std::vector<measured> &sizes, const std::vector<cut> &pages) {
            std::vector<std::vector<std::size_t>> out(pages.size());
            for (std::size_t i = 0; i < sizes.size(); ++i) {
                const rect &box = sizes[i].box;
                // Its top above the page's bottom (a hairline's 2 px past it too), its bottom below the page's top.
                auto page = std::ranges::partition_point(pages, [&](const cut &each) { return !(box.top() < each.bottom + 2); });
                for (; page != pages.end() && box.bottom() > page->top - 1; ++page) out[static_cast<std::size_t>(page - pages.begin())].push_back(i);
            }
            return out;
        }

        // The items wholly inside a band of a document (top to bottom, a pixel's leeway), in drawing order.
        static std::vector<std::size_t> items_within(const std::vector<measured> &sizes, const std::vector<std::size_t> &by_top, const double top,
                                                     const double bottom) {
            std::vector<std::size_t> out;
            auto at = std::ranges::partition_point(by_top, [&](const std::size_t i) { return sizes[i].box.top() < top - 1; });
            for (; at != by_top.end() && sizes[*at].box.top() <= bottom + 1; ++at)
                if (sizes[*at].box.bottom() <= bottom + 1) out.push_back(*at);
            std::ranges::sort(out);
            return out;
        }

        static void draw_part(pdflite::writer &file, const graphics::drawing &picture, const std::vector<measured> &sizes, const std::vector<std::size_t> &candidates,
                              const cut &part, const rect &area) {
            graphics::drawing shown;
            double below = 0; // how far a line's descender reaches past the page's cut
            const auto &items = picture.items();
            for (const std::size_t i: candidates) {
                const auto &[box, reach] = sizes[i];
                // A thin line just past a cut (a table row's bottom border) ends the page before
                // rather than starting the next one alone.
                const bool hairline = box.height() <= 2 && !atomic(items[i]);
                if (hairline && part.top > 0 && box.top() >= part.top - 0.01 && box.top() < part.top + 2) continue;
                if (hairline && box.top() >= part.bottom && box.top() < part.bottom + 2) {
                    below = std::max(below, box.bottom() - part.bottom);
                    shown.add(items[i]);
                    continue;
                }
                if (box.bottom() <= part.top + 0.01 || box.top() >= part.bottom) continue;
                // What reaches only a little past a cut is on the page its top is on, all of it.
                if (box.top() < part.top - 0.01 && box.bottom() <= part.top + reach) continue;
                if (box.top() < part.bottom && box.bottom() <= part.bottom + reach) below = std::max(below, box.bottom() - part.bottom);
                shown.add(items[i]);
            }
            shown.apply(transform::translate(0, -part.top).then(transform::scale(points_per_px)).then(transform::translate(area.left(), area.top())));
            file.push_clip(to_path(rect{area.left(), area.top(), area.width(), (part.bottom - part.top + below) * points_per_px}));
            file.draw(shown);
            file.pop_clip();
        }

        // Where y (px) in a document cut into pages lands: its page and the point on it.
        struct placed {
            unsigned page;
            double x, y;
        };

        template<typename PageOf>
        [[nodiscard]] placed place(const std::vector<cut> &pages, PageOf page_of, const shape &form, const double x, const double y) const {
            const auto i = cut_at(pages, y);
            const unsigned page = page_of(i);
            const rect area = content_area(page, form);
            return {page, area.left() + x * points_per_px, area.top() + (y - pages[i].top) * points_per_px};
        }

        [[nodiscard]] std::optional<placed> content_place(const flow &f, const double x, const double y) const {
            auto at = place(f.cuts, [&](const std::size_t i) { return page_of(f, i); }, *f.form, x, y);
            at.y += f.lead_of(cut_at(f.cuts, y)) * points_per_px;
            return at;
        }

        [[nodiscard]] std::optional<placed> toc_place(const double x, const double y) const {
            if (toc_cuts.empty()) return std::nullopt;
            return place(toc_cuts, [&](const std::size_t i) { return page_of_toc(i); }, main_shape(), x, y);
        }

        // Each flow's ids and <a name>s, where their first element's top left is (px): looked up
        // rather than searched for link by link (which took the links times the document's length).
        struct anchors {
            std::map<std::string, std::pair<double, double>, std::less<>> ids, names;
        };

        [[nodiscard]] std::vector<anchors> anchors_of() const {
            std::vector<anchors> all;
            for (const auto &f: flows) {
                auto &each = all.emplace_back();
                for (const auto &element: f.content->select("[id]")) {
                    const rect box = element.box();
                    each.ids.emplace(element.attribute("id").value_or(""), std::pair{box.left(), box.top()});
                }
                for (const auto &element: f.content->select("a[name]")) {
                    const rect box = element.box();
                    each.names.emplace(element.attribute("name").value_or(""), std::pair{box.left(), box.top()});
                }
            }
            return all;
        }

        // Where an element with this id (or an <a name>) is, in whichever flow has it.
        [[nodiscard]] std::optional<placed> target(const std::vector<anchors> &all, const std::string &id) const {
            for (std::size_t i = 0; i < flows.size() && i < all.size(); ++i) {
                const auto &each = all[i];
                const auto *found = [&]() -> const std::pair<double, double> * {
                    if (const auto at = each.ids.find(id); at != each.ids.end()) return &at->second;
                    if (const auto at = each.names.find(id); at != each.names.end()) return &at->second;
                    return nullptr;
                }();
                if (found) return content_place(flows[i], found->first, found->second);
            }
            return std::nullopt;
        }

        // The links in a document, where(x, y) placing a point of it (px) on its page.
        void add_links(pdflite::writer &file, const std::vector<anchors> &all, const litehtml::html &document,
                       const std::function<std::optional<placed>(double, double)> &where) const {
            for (const auto &link: document.select("a[href]")) {
                const auto href = link.attribute("href").value_or("");
                const rect box = link.box();
                const auto at = where(box.left(), box.top());
                if (href.empty() || !at || box.width() <= 0 || box.height() <= 0) continue;
                file.set_page(at->page);
                const rect area{at->x, at->y, box.width() * points_per_px, box.height() * points_per_px};
                if (href.starts_with("#page=")) {
                    try {
                        const auto target = std::stoul(href.substr(6));
                        if (target >= 1 && target <= page_count()) file.add_link(static_cast<unsigned>(target), area);
                    } catch (const std::exception &) {
                        // not a number: no link
                    }
                } else if (href.starts_with('#')) {
                    if (const auto to = target(all, href.substr(1))) file.add_link(to->page, area, std::max(0.0, to->y - 4));
                } else {
                    file.add_link(litehtml::html::resolve(href, settings.html.base_url), area);
                }
            }
        }

        void add_outline(pdflite::writer &file) const {
            if (!settings.toc_headings.empty()) {
                int top = 6;
                for (const auto &f: flows)
                    for (const auto &each: f.headings) top = std::min(top, each.level);
                for (const auto &f: flows)
                    for (const auto &each: f.headings) {
                        const auto at = content_place(f, 0, std::max(each.top, f.cuts[cut_at(f.cuts, each.inside)].top));
                        file.add_outline(each.text, at->page, at->y, each.level - top);
                    }
                return;
            }
            bool titled = false, any = false;
            for (const auto &f: flows)
                for (const auto &each: f.markers) {
                    any = true;
                    if (each.tag == "subsection") continue;
                    const auto at = content_place(f, 0, each.top);
                    if (each.tag == "subtitle") titled = true;
                    file.add_outline(each.text, at->page, at->y, each.tag == "section" && titled ? 1 : 0);
                }
            if (!any)
                for (const auto &f: flows)
                    for (const auto &heading: f.content->select("h1, h2, h3")) {
                        const auto at = content_place(f, 0, heading.box().top());
                        file.add_outline(heading.text(), at->page, at->y, heading.name()[1] - '1');
                    }
        }

        void draw_margins(pdflite::writer &file, const unsigned page, const shape &form) const {
            const sc::graphics::stroke red{sc::color{0.65, 0, 0}, 0.5}, green{sc::color{0.5, 0.65, 0}, 0.5};
            const double left = points(settings.margins.left), right = form.page_width - points(settings.margins.right);
            const double top = margin_top(page), bottom = form.page_height - points(settings.margins.bottom);
            file.draw(rect{left, top, right - left, bottom - top}, red);
            if (header_height(page, form) > 0) file.draw(rect{left, top, right - left, header_height(page, form)}, green);
            if (form.footer > 0) file.draw(rect{left, bottom - form.footer * points_per_px, right - left, form.footer * points_per_px}, green);
        }

        void save(const std::filesystem::path &path) const {
            checked();
            std::optional<pdflite::writer> file;
            // Every page in its own orientation: the first's the file's, the rest added as they are.
            const auto first_turned = shape_of(1).turned;
            if (settings.protection) file.emplace(path, settings.size, first_turned, *settings.protection);
            else file.emplace(path, settings.size, first_turned);
            file->builtin_fonts(settings.builtin_fonts);
            file->image_resolution(settings.image_resolution);
            for (unsigned page = 2; page <= page_count(); ++page) file->new_page(settings.size, shape_of(page).turned);

            for (const auto &f: flows) {
                const auto on_page = items_by_page(f.recorded_sizes, f.cuts);
                // The items by top, and each table's header rows drawn once, for the pages that repeat them.
                std::vector<std::size_t> by_top;
                std::map<std::size_t, graphics::drawing> heads;
                for (std::size_t i = 0; i < f.cuts.size(); ++i) {
                    checked();
                    const unsigned page = page_of(f, i);
                    file->set_page(page);
                    rect area = content_area(page, *f.form);
                    if (const double lead = f.lead_of(i); lead > 0) {
                        // The table's header rows again, then the page's own part below them.
                        const auto &band = f.bands[f.lead_bands[i]];
                        auto found = heads.find(f.lead_bands[i]);
                        if (found == heads.end()) {
                            if (by_top.empty()) {
                                by_top.resize(f.recorded_sizes.size());
                                for (std::size_t k = 0; k < by_top.size(); ++k) by_top[k] = k;
                                std::ranges::stable_sort(by_top, {}, [&](const std::size_t k) { return f.recorded_sizes[k].box.top(); });
                            }
                            graphics::drawing rows;
                            const auto &items = f.recorded.items();
                            // A pixel's leeway: litehtml rounds boxes (a cell's background) to whole pixels
                            for (const std::size_t k: items_within(f.recorded_sizes, by_top, band.head_top, band.head_bottom)) rows.add(items[k]);
                            found = heads.emplace(f.lead_bands[i], std::move(rows)).first;
                        }
                        graphics::drawing head = found->second;
                        head.apply(transform::translate(0, -band.head_top).then(transform::scale(points_per_px)).then(transform::translate(area.left(), area.top())));
                        file->draw(head);
                        area = rect{area.left(), area.top() + lead * points_per_px, area.width(), std::max(1.0, area.height() - lead * points_per_px)};
                    }
                    draw_part(*file, f.recorded, f.recorded_sizes, on_page[i], f.cuts[i], area);
                }
            }
            const auto toc_on_page = items_by_page(toc_sizes, toc_cuts);
            for (std::size_t i = 0; i < toc_cuts.size(); ++i) {
                checked();
                const unsigned page = page_of_toc(i);
                file->set_page(page);
                draw_part(*file, toc_recorded, toc_sizes, toc_on_page[i], toc_cuts[i], content_area(page, main_shape()));
            }
            const auto all_anchors = anchors_of();
            for (const auto &f: flows) add_links(*file, all_anchors, *f.content, [&](const double x, const double y) { return content_place(f, x, y); });
            if (toc) add_links(*file, all_anchors, *toc, [&](const double x, const double y) { return toc_place(x, y); });

            std::map<std::string, part> headers, footers; // laid out once for every page that shows the same
            for (unsigned page = 1; page <= page_count(); ++page) {
                checked();
                file->set_page(page);
                const shape &form = shape_of(page);
                const double left = points(settings.margins.left);
                const auto fixed_at = [&](const double top) {
                    return [=](const double x, const double y) -> std::optional<placed> {
                        return placed{page, left + x * points_per_px, top + y * points_per_px};
                    };
                };
                if (!settings.header.empty()) {
                    std::optional<litehtml::html> alone;
                    auto [picture, header] = part_for(headers, settings.header, page, form, alone);
                    picture.apply(transform::scale(points_per_px).then(transform::translate(left, margin_top(page))));
                    file->draw(picture);
                    add_links(*file, all_anchors, *header, fixed_at(margin_top(page)));
                }
                if (!settings.footer.empty()) {
                    std::optional<litehtml::html> alone;
                    auto [picture, bottom] = part_for(footers, settings.footer, page, form, alone);
                    const double top = form.page_height - points(settings.margins.bottom) - form.footer * points_per_px;
                    picture.apply(transform::scale(points_per_px).then(transform::translate(left, top)));
                    file->draw(picture);
                    add_links(*file, all_anchors, *bottom, fixed_at(top));
                }
                if (settings.draw_margins) draw_margins(*file, page, form);
            }

            checked();
            if (settings.outline) add_outline(*file);
            auto metadata = settings.metadata;
            if (!metadata.contains("Title") && !flows.front().content->title().empty()) metadata["Title"] = flows.front().content->title();
            if (!metadata.contains("Producer")) metadata["Producer"] = "simply-cpp-html2pdf " SC_HTML2PDF_VERSION " (simply-cpp-pdflite " + std::string{pdflite::version()} + ")";
            for (const auto &[key, value]: metadata) file->metadata(key, value);
            file->close();
        }
    };

    html2pdf::converter::converter(const std::string_view html) : converter(html, options{}) {
    }

    html2pdf::converter::converter(const std::string_view html, options settings) : converter(html, std::move(settings), {}) {
    }

    html2pdf::converter::converter(const std::string_view html, options settings, std::function<void()> check)
        : impl_(std::make_unique<impl>(std::vector<run>{{std::string{html}, settings.turned}}, std::move(settings), std::move(check))) {
    }

    html2pdf::converter::converter(const std::vector<run> &runs, options settings, std::function<void()> check)
        : impl_(std::make_unique<impl>(runs, std::move(settings), std::move(check))) {
    }

    html2pdf::converter::converter(converter &&) noexcept = default;
    html2pdf::converter &html2pdf::converter::operator=(converter &&) noexcept = default;
    html2pdf::converter::~converter() = default;

    unsigned html2pdf::converter::page_count() const { return impl_->page_count(); }

    const std::vector<html2pdf::cut> &html2pdf::converter::cuts() const { return impl_->all_cuts; }

    void html2pdf::converter::save(const std::filesystem::path &file) const {
        try {
            impl_->save(file);
        } catch (...) {
            // Stopped part way (a check that threw, a write that failed): no half-written file.
            std::error_code ignored;
            std::filesystem::remove(file, ignored);
            throw;
        }
    }

    std::string html2pdf::converter::bytes() const {
        // sc::pdflite::writer only writes files.
        std::string name = (std::filesystem::temp_directory_path() / "sc-html2pdf-XXXXXX").string();
        const int descriptor = mkstemp(name.data());
        if (descriptor < 0) throw std::runtime_error("sc::html2pdf: can't make a temporary file in " + std::filesystem::temp_directory_path().string());
        ::close(descriptor);
        const std::filesystem::path path{name};
        struct removed {
            const std::filesystem::path &path;
            ~removed() {
                std::error_code ignored;
                std::filesystem::remove(path, ignored);
            }
        } guard{path};
        impl_->save(path);
        std::ifstream in{path, std::ios::binary};
        if (!in) throw std::runtime_error("sc::html2pdf: can't read back " + name);
        return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    }
}
