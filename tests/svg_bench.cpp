// Times one SVG used as the background of many boxes, as a page of disks or labels does: every box
// draws the same picture, which should be read once and written into the file once.
//
//     bench-html2pdf-svg [kilobytes of SVG, default 195] [boxes, default 854] [output.pdf]
//
// Prints the seconds, the file's size and the peak memory. The SVG is made up here: paths with
// curves, a few texts and a gradient, about as many bytes as asked.

#include <sc/html2pdf/html2pdf.h>
#include <sc/core/base64.h>

#include <sys/resource.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

namespace {
    std::string made_up_svg(const std::size_t kilobytes) {
        std::string svg = "<svg xmlns='http://www.w3.org/2000/svg' width='314' height='314' viewBox='0 0 314 314'>"
                          "<defs><linearGradient id='g' x1='0' y1='0' x2='1' y2='1'><stop offset='0' stop-color='#fde'/>"
                          "<stop offset='1' stop-color='#9cf'/></linearGradient></defs>"
                          "<circle cx='157' cy='157' r='155' fill='url(#g)' stroke='#036' stroke-width='2'/>"
                          "<text x='157' y='40' font-family='sans-serif' font-size='14' text-anchor='middle'>MADE UP DISK</text>"
                          "<text x='157' y='290' font-family='sans-serif' font-size='10' text-anchor='middle'>Example only</text>";
        for (unsigned i = 0; svg.size() < kilobytes * 1000; ++i) {
            const double a = i * 0.37, r = 60 + (i % 90);
            char piece[256];
            std::snprintf(piece, sizeof piece, "<path d='M%.2f %.2f C%.2f %.2f %.2f %.2f %.2f %.2f' fill='none' stroke='#%02x%02x%02x' stroke-width='0.6'/>",
                          157 + r * std::cos(a), 157 + r * std::sin(a), 157 + r * std::cos(a + 1), 157 - r * std::sin(a + 2), 157 - r * std::cos(a + 2),
                          157 + r * std::sin(a + 1), 157 + r * std::cos(a + 3), 157 + r * std::sin(a + 3), (i * 7) % 256, (i * 13) % 256, (i * 29) % 256);
            svg += piece;
        }
        return svg + "</svg>";
    }
}

int main(int argc, char **argv) {
    const std::size_t kilobytes = argc > 1 ? std::stoul(argv[1]) : 195;
    const std::size_t boxes = argc > 2 ? std::stoul(argv[2]) : 854;
    const std::filesystem::path output = argc > 3 ? argv[3] : std::filesystem::temp_directory_path() / "bench-html2pdf-svg.pdf";

    const std::string svg = made_up_svg(kilobytes);
    const std::string css = ".d{width:83mm;height:83mm;background-image:url(data:image/svg+xml;base64," + sc::base64::encode(svg) +
                            ");background-repeat:no-repeat;background-size:83mm 83mm} .d p{padding-top:30mm;text-align:center;margin:0}"
                            " table.p{border-collapse:separate;border-spacing:3mm} td{padding:0}";
    std::string html = "<table class=p><tr>";
    for (std::size_t i = 0; i < boxes; ++i) {
        html += "<td><div class=d><p>Made up " + std::to_string(i + 1) + "<br><b>TEST " + std::to_string(100 + i) + " GP</b></p></div></td>";
        if (i % 2) html += "</tr><tr>";
    }
    html += "</tr></table>";

    sc::html2pdf::options settings;
    settings.css = css;
    settings.margins = {12, 5, 6, 14, 12};
    const auto start = std::chrono::steady_clock::now();
    sc::html2pdf::converter pdf{html, settings};
    pdf.save(output);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
    const double peak_mb = static_cast<double>(usage.ru_maxrss) / 1e6;
#else
    const double peak_mb = static_cast<double>(usage.ru_maxrss) / 1e3;
#endif
    std::printf("svg %.1f kB x %zu: %.2f s, %.3f MB, %u pages, peak %.0f MB\n", static_cast<double>(svg.size()) / 1000, boxes, seconds,
                static_cast<double>(std::filesystem::file_size(output)) / 1e6, pdf.page_count(), peak_mb);
}
