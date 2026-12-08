#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace realmheart::services::companion {

// Detached-panel content model (Architecture §5.3/§5.4). Pure and GTK-free:
// the sanitised-HTML and markdown-subset parsers below produce this model,
// the GTK panel surface renders it. Nothing outside the subset survives
// parsing — scripting and remote media never reach the model.

struct PanelRun {
    std::string text;
    bool bold = false;
    bool italic = false;
    bool code = false;
    bool underline = false;
    std::string link_url; // empty = not a link; only http/https/mailto survive

    bool operator==(const PanelRun&) const = default;
};

struct PanelImage {
    std::string path;                // local filesystem path (file:// stripped), or empty
    std::vector<std::uint8_t> bytes; // decoded data-URI payload, or empty
    std::string mime;                // data-URI mime type (image/...), or empty
    std::string alt;

    bool operator==(const PanelImage&) const = default;
};

enum class PanelBlockKind { Heading, Paragraph, List, CodeBlock, Table, Image, HorizontalRule };

struct PanelBlock {
    PanelBlockKind kind = PanelBlockKind::Paragraph;
    int level = 0;                            // Heading: 1..6
    std::vector<PanelRun> runs;               // Heading / Paragraph
    bool ordered = false;                     // List
    std::vector<std::vector<PanelRun>> items; // List items (each item's runs)
    std::string code;                         // CodeBlock (verbatim)
    std::vector<std::vector<std::vector<PanelRun>>> rows; // rows -> cells -> runs
    PanelImage image;                         // Image

    bool operator==(const PanelBlock&) const = default;
};

struct PanelDocument {
    std::string title;
    std::vector<PanelBlock> blocks;

    [[nodiscard]] bool empty() const { return blocks.empty(); }
    bool operator==(const PanelDocument&) const = default;
};

// HTML subset per §5.4: headings, paragraphs, lists, tables, code,
// emphasis, local/data-URI images, external links. script/style/iframe/
// object/embed/form controls/svg are dropped with their contents; remote
// (http/https) images degrade to their alt text. Malformed markup is
// tolerated: unclosed tags auto-close, stray closers are ignored.
PanelDocument parse_panel_html(const std::string& html);

// Markdown subset: ATX headings, paragraphs, `-`/`1.` lists, fenced code,
// pipe tables, **bold**, *italic*, `code`, [links](https/mailto only),
// ![images](local or data-URI only). Anything else is plain text.
PanelDocument parse_panel_markdown(const std::string& markdown);

// Link policy sink check (http/https/mailto only), shared with the panel
// surface so hand-built runs are re-validated before any launch.
bool panel_link_url_allowed(const std::string& url);

// Header-only image dimension probe (no decode). Returns (width, height)
// for PNG/GIF/BMP/JPEG/WebP(VP8X/VP8L/VP8)/ICO inputs, or nullopt when the
// format/dimensions cannot be determined — callers must fail closed.
std::optional<std::pair<unsigned int, unsigned int>> probe_panel_image_dimensions(
    const std::vector<std::uint8_t>& bytes);

} // namespace realmheart::services::companion
