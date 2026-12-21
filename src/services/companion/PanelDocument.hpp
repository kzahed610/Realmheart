#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace realmheart::services::companion {

class JsonValue;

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
    std::string remote_url;          // http(s) URL (structured builder only); empty otherwise
    std::string path;                // local filesystem path (file:// stripped), or empty
    std::vector<std::uint8_t> bytes; // decoded data-URI payload, or empty
    std::string mime;                // data-URI mime type (image/...), or empty
    std::string alt;

    bool operator==(const PanelImage&) const = default;
};

enum class PanelBlockKind {
    Heading,
    Paragraph,
    List,
    CodeBlock,
    Table,
    Image,
    HorizontalRule,
    Chart,
    Diagram,
    Card,
};

struct PanelChartSeries {
    std::string label;
    std::vector<double> values;

    bool operator==(const PanelChartSeries&) const = default;
};

struct PanelChart {
    std::string chart_type; // "bar" | "line" | "pie"
    std::string title;
    std::vector<std::string> categories;
    std::vector<PanelChartSeries> series;

    bool operator==(const PanelChart&) const = default;
};

struct PanelNode {
    std::string id;
    std::string label;
    std::string subtitle; // optional second line in diagram nodes

    bool operator==(const PanelNode&) const = default;
};

struct PanelEdge {
    std::string from;
    std::string to;
    std::string label;

    bool operator==(const PanelEdge&) const = default;
};

struct PanelDiagram {
    std::string title;
    std::string direction; // "TD" (default) | "LR" | "RL" | "BT"
    std::vector<PanelNode> nodes;
    std::vector<PanelEdge> edges;

    bool operator==(const PanelDiagram&) const = default;
};

struct PanelBlock {
    PanelBlockKind kind = PanelBlockKind::Paragraph;
    int level = 0;                            // Heading: 1..6
    std::vector<PanelRun> runs;               // Heading / Paragraph
    bool ordered = false;                     // List
    std::vector<std::vector<PanelRun>> items; // List items (each item's runs)
    std::string code;                         // CodeBlock (verbatim)
    std::vector<std::vector<std::vector<PanelRun>>> rows; // rows -> cells -> runs
    bool has_header = true; // Table: row 0 is a header (gold/head style)
    PanelImage image;                                     // Image
    std::string card_title;                             // Card
    PanelChart chart;                                     // Chart
    PanelDiagram diagram;                                 // Diagram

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

// Markdown-lite -> escaped Pango markup for GtkLabel titles (emphasis
// works in panel/card/chart/diagram titles; literal text is escaped so
// agent-supplied markup can never inject tags).
std::string panel_md_to_pango_markup(const std::string& text);

// Link policy sink check (http/https/mailto only), shared with the panel
// surface so hand-built runs are re-validated before any launch.
bool panel_link_url_allowed(const std::string& url);

// Mermaid subset -> diagram model: `graph TD|LR|RL|BT` / `flowchart ...`
// headers, node shapes A[label] A(label) A((label)) A{label} A[[label]],
// edges --> --- -.-> -.- ==> === with -- text --> / -->|text| labels and
// `&` fan-out, `subgraph` flattened. Unknown statements are ignored.
PanelDiagram parse_mermaid_diagram(const std::string& source);

// Structured document builder for the plugin transport: consumes the
// JSON schema documented on parse_panel_markdown's sibling builders —
// {title?, blocks:[{kind, ...}]} with kinds heading/paragraph/list/code/
// table/image/chart/diagram/mermaid/markdown/html/hr. Unknown kinds and
// malformed blocks are skipped; returns nullopt only when the root shape
// is wrong. Image budget (count/bytes) is enforced like the parsers.
std::optional<PanelDocument> panel_document_from_json(const JsonValue& root);

// Header-only image dimension probe (no decode). Returns (width, height)
// for PNG/GIF/BMP/JPEG/WebP(VP8X/VP8L/VP8)/ICO inputs, or nullopt when the
// format/dimensions cannot be determined — callers must fail closed.
std::optional<std::pair<unsigned int, unsigned int>> probe_panel_image_dimensions(
    const std::vector<std::uint8_t>& bytes);

// Kahn topological layering for diagrams: longest-path layers with cycles
// broken into one final sink layer (bounded layer count). Pure logic.
struct PanelDiagramLayout {
    std::map<std::string, int> layer_of;
    std::map<int, int> layer_sizes;
    int layer_count = 1;
    int max_layer_size = 1;
};

PanelDiagramLayout panel_diagram_layers(const PanelDiagram& diagram);

} // namespace realmheart::services::companion
