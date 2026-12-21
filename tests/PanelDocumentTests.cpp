#include "services/companion/GatewayProtocol.hpp"
#include "services/companion/PanelDocument.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace realmheart::services::companion;

int g_checks = 0;

void require(bool condition, const std::string& message) {
    ++g_checks;
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

std::string runs_text(const std::vector<PanelRun>& runs) {
    std::string out;
    for (const PanelRun& run : runs) {
        out += run.text;
    }
    return out;
}

const PanelBlock* block_at(const PanelDocument& doc, std::size_t index) {
    return index < doc.blocks.size() ? &doc.blocks[index] : nullptr;
}

void test_trim_edges_keeps_content() {
    // HCW-029: disjoint leading/trailing trims must not erase the
    // content between them (runs ["x", " "] deleted the "x").
    const auto doc = parse_panel_html("<p>x<b> </b></p>");
    const PanelBlock* block = block_at(doc, 0);
    require(block != nullptr, "trim: block exists");
    require(runs_text(block->runs) == "x", "trim: content survives trailing ws run");
    const auto doc2 = parse_panel_html("<p>  <b> </b> y <i> </i> </p>");
    const PanelBlock* block2 = block_at(doc2, 0);
    require(block2 != nullptr, "trim2: block exists");
    require(runs_text(block2->runs) == "y", "trim2: both edges trimmed, content kept");
}

void test_html_basic_styles_and_entities() {
    const auto doc = parse_panel_html(
        "<p>Hello <b>bold <i>both</i></b> &amp; <code>x = 1</code> &lt;tag&gt;</p>");
    require(doc.blocks.size() == 1, "html basic: one paragraph");
    const PanelBlock* block = block_at(doc, 0);
    require(block != nullptr && block->kind == PanelBlockKind::Paragraph, "html basic: paragraph kind");
    require(runs_text(block->runs) == "Hello bold both & x = 1 <tag>", "html basic: text + entities");
    bool saw_bold_italic = false;
    bool saw_code = false;
    for (const PanelRun& run : block->runs) {
        if (run.text == "both") {
            saw_bold_italic = run.bold && run.italic;
        }
        if (run.text == "x = 1") {
            saw_code = run.code;
        }
    }
    require(saw_bold_italic, "html basic: nested bold+italic run");
    require(saw_code, "html basic: code run");
}

void test_html_strip_tags_and_attrs() {
    const auto doc = parse_panel_html(
        "<p>keep</p><script>alert('x')</script><style>.a{}</style>"
        "<p onclick=\"evil()\">also keep</p><iframe src=\"https://x.test\"></iframe><p>end</p>");
    require(doc.blocks.size() == 3, "html strip: script/style/iframe contents dropped");
    require(runs_text(doc.blocks[0].runs) == "keep", "html strip: first para intact");
    require(runs_text(doc.blocks[1].runs) == "also keep", "html strip: event attrs ignored, text kept");
    require(runs_text(doc.blocks[2].runs) == "end", "html strip: last para intact");
}

void test_html_links_and_images_policy() {
    const std::string home = std::getenv("HOME") != nullptr ? std::getenv("HOME") : "/home/user";
    const auto doc = parse_panel_html(
        "<p><a href=\"https://example.com/x\">good</a> <a href=\"javascript:alert(1)\">bad</a></p>"
        "<img src=\"https://evil.test/px.png\" alt=\"remote alt\">"
        "<img src=\"data:image/png;base64,aGVsbG8=\" alt=\"tiny\">"
        "<img src=\"file://" +
        home + "/pic%20one.png\" alt=\"local\">");
    require(doc.blocks.size() == 4, "html policy: para + alt-para + 2 image blocks");
    const PanelBlock* para = block_at(doc, 0);
    bool saw_good_link = false;
    bool saw_bad_plain = false;
    for (const PanelRun& run : para->runs) {
        if (run.text == "good") {
            saw_good_link = run.link_url == "https://example.com/x";
        }
        if (run.text.find("bad") != std::string::npos) {
            saw_bad_plain = run.link_url.empty();
        }
    }
    require(saw_good_link, "html policy: https link kept");
    require(saw_bad_plain, "html policy: javascript: link degraded to plain text");
    const PanelBlock* alt_block = block_at(doc, 1);
    require(alt_block != nullptr && alt_block->kind == PanelBlockKind::Paragraph &&
                runs_text(alt_block->runs) == "remote alt",
            "html policy: remote image degrades to alt text");
    const PanelBlock* data_img = block_at(doc, 2);
    require(data_img != nullptr && data_img->kind == PanelBlockKind::Image, "html policy: data image block");
    require(data_img->image.bytes == std::vector<std::uint8_t>{'h', 'e', 'l', 'l', 'o'} &&
                data_img->image.mime == "image/png",
            "html policy: data URI base64 decoded");
    const PanelBlock* local_img = block_at(doc, 3);
    require(local_img != nullptr && local_img->image.path == home + "/pic one.png",
            "html policy: file:// path stripped + percent-decoded + HOME-confined");
}

void test_html_structure_blocks() {
    const auto doc = parse_panel_html(
        "<title>My Title</title><h2>Head</h2><ul><li>one</li><li>two <b>b</b></li></ul>"
        "<pre>line1\nline2</pre>"
        "<table><tr><th>A</th><th>B</th></tr><tr><td>1</td><td>2</td></tr></table><hr><p>tail</p>");
    require(doc.title == "My Title", "html structure: title captured");
    require(doc.blocks.size() == 6, "html structure: heading/list/pre/table/hr/para");
    const PanelBlock* heading = block_at(doc, 0);
    require(heading != nullptr && heading->kind == PanelBlockKind::Heading && heading->level == 2 &&
                runs_text(heading->runs) == "Head",
            "html structure: h2 heading");
    const PanelBlock* list = block_at(doc, 1);
    require(list != nullptr && list->kind == PanelBlockKind::List && !list->ordered &&
                list->items.size() == 2 && runs_text(list->items[1]) == "two b",
            "html structure: ul items");
    const PanelBlock* pre = block_at(doc, 2);
    require(pre != nullptr && pre->kind == PanelBlockKind::CodeBlock && pre->code == "line1\nline2",
            "html structure: pre verbatim");
    const PanelBlock* table = block_at(doc, 3);
    require(table != nullptr && table->kind == PanelBlockKind::Table && table->rows.size() == 2 &&
                table->rows[0].size() == 2 && runs_text(table->rows[1][1]) == "2",
            "html structure: table rows/cells");
    const PanelBlock* rule = block_at(doc, 4);
    require(rule != nullptr && rule->kind == PanelBlockKind::HorizontalRule, "html structure: hr block");
}

void test_html_malformed_tolerated() {
    const auto doc = parse_panel_html("<p>open <b>bold forever<p>second</div> stray <unknown>u</unknown>");
    require(doc.blocks.size() == 3, "html malformed: unclosed tags still yield blocks");
    require(runs_text(doc.blocks[0].runs) == "open bold forever", "html malformed: first para text");
    require(runs_text(doc.blocks[1].runs) == "second", "html malformed: second para before div close");
    require(runs_text(doc.blocks[2].runs) == "stray u",
            "html malformed: unknown tags transparent, stray closer is a block boundary");
}

void test_markdown_blocks_and_inline() {
    const auto doc = parse_panel_markdown(
        "# Title **bold**\n\n"
        "A paragraph with *italic*, `code`, and [link](https://example.com).\n"
        "still same paragraph.\n\n"
        "- one\n"
        "- two\n\n"
        "1. first\n"
        "2. second\n");
    require(doc.blocks.size() == 4, "md: heading/para/ul/ol blocks");
    const PanelBlock* heading = block_at(doc, 0);
    require(heading != nullptr && heading->kind == PanelBlockKind::Heading && heading->level == 1,
            "md: atx heading");
    const PanelBlock* para = block_at(doc, 1);
    require(para != nullptr &&
                runs_text(para->runs) ==
                    "A paragraph with italic, code, and link. still same paragraph.",
            "md: paragraph joins lines, inline stripped to runs");
    bool saw_link = false;
    bool saw_code = false;
    for (const PanelRun& run : para->runs) {
        if (run.text == "link") {
            saw_link = run.link_url == "https://example.com";
        }
        if (run.text == "code") {
            saw_code = run.code;
        }
    }
    require(saw_link, "md: link run carries url");
    require(saw_code, "md: code span run");
    const PanelBlock* ul = block_at(doc, 2);
    require(ul != nullptr && ul->kind == PanelBlockKind::List && !ul->ordered && ul->items.size() == 2,
            "md: bullet list");
    const PanelBlock* ol = block_at(doc, 3);
    require(ol != nullptr && ol->kind == PanelBlockKind::List && ol->ordered && ol->items.size() == 2,
            "md: ordered list");
}

void test_markdown_fence_and_table() {
    const auto doc = parse_panel_markdown(
        "```cpp\n"
        "int **not bold**;\n"
        "```\n\n"
        "| Name | Value |\n"
        "| --- | --- |\n"
        "| a | 1 |\n"
        "| b | 2 |\n");
    require(doc.blocks.size() == 2, "md fence/table: two blocks");
    const PanelBlock* code = block_at(doc, 0);
    require(code != nullptr && code->kind == PanelBlockKind::CodeBlock &&
                code->code == "int **not bold**;",
            "md fence: contents verbatim, markers not parsed");
    const PanelBlock* table = block_at(doc, 1);
    require(table != nullptr && table->kind == PanelBlockKind::Table && table->rows.size() == 3 &&
                runs_text(table->rows[0][0]) == "Name" && runs_text(table->rows[2][1]) == "2",
            "md fence/table: table rows");
}

void test_markdown_images_and_bad_links() {
    const std::string home = std::getenv("HOME") != nullptr ? std::getenv("HOME") : "/home/user";
    const auto doc = parse_panel_markdown(
        "![local](" +
        home +
        "/pic.png)\n\n"
        "![remote](https://evil.test/x.png)\n\n"
        "Text [bad](javascript:alert(1)) end.\n");
    require(doc.blocks.size() == 3, "md images: image block, alt para, text para");
    const PanelBlock* img = block_at(doc, 0);
    require(img != nullptr && img->kind == PanelBlockKind::Image &&
                img->image.path == home + "/pic.png",
            "md images: local path image block");
    const PanelBlock* alt = block_at(doc, 1);
    require(alt != nullptr && alt->kind == PanelBlockKind::Paragraph &&
                runs_text(alt->runs) == "remote",
            "md images: remote image degrades to alt text");
    const PanelBlock* text = block_at(doc, 2);
    bool bad_is_plain = true;
    for (const PanelRun& run : text->runs) {
        if (run.link_url.find("javascript") != std::string::npos) {
            bad_is_plain = false;
        }
    }
    require(bad_is_plain, "md images: javascript: link degraded to plain text");
}

void test_bad_data_uri_dropped() {
    const auto doc = parse_panel_html("<p>x</p><img src=\"data:image/png;base64,!!!not-base64!!!\" alt=\"broken\">");
    require(doc.blocks.size() == 2, "data uri: bad payload drops image, keeps alt para");
    require(doc.blocks[1].kind == PanelBlockKind::Paragraph && runs_text(doc.blocks[1].runs) == "broken",
            "data uri: alt fallback");
    const auto empty = parse_panel_html("<script>only script</script>");
    require(empty.empty(), "data uri: script-only document is empty");
}

void test_unquoted_attributes() {
    const std::string home = std::getenv("HOME") != nullptr ? std::getenv("HOME") : "/home/user";
    const auto doc = parse_panel_html(
        "<p><a href=https://example.com/x>u</a></p>"
        "<img src=" +
        home +
        "/x.png alt=y>"
        "<img src=" +
        home +
        "/z.png/>");
    require(doc.blocks.size() == 3, "unquoted: para + 2 images");
    bool saw_link = false;
    for (const PanelRun& run : doc.blocks[0].runs) {
        if (run.text == "u") {
            saw_link = run.link_url == "https://example.com/x";
        }
    }
    require(saw_link, "unquoted: href with slashes kept whole");
    require(doc.blocks[1].kind == PanelBlockKind::Image && doc.blocks[1].image.path == home + "/x.png",
            "unquoted: absolute src kept");
    require(doc.blocks[2].kind == PanelBlockKind::Image && doc.blocks[2].image.path == home + "/z.png",
            "unquoted: self-closing slash stripped from value");
}

void test_image_policy_hardening() {
    // SVG data URI: PHN2Zy8+ is base64 for "<svg/>".
    const auto svg = parse_panel_html("<img src=\"data:image/svg+xml;base64,PHN2Zy8+\" alt=\"svgalt\">");
    require(svg.blocks.size() == 1 && svg.blocks[0].kind == PanelBlockKind::Paragraph &&
                runs_text(svg.blocks[0].runs) == "svgalt",
            "hardening: SVG data URI rejected to alt text");
    // Oversize decoded payload (>2 MiB) rejected. (The 1 MiB input cap
    // truncates first on this path; either way no oversize image survives.)
    const std::string big(3 * 1024 * 1024, 'A');
    const auto oversize = parse_panel_html("<img src=\"data:image/png;base64," + big + "\" alt=\"bigalt\">");
    bool oversize_invariant = true;
    for (const PanelBlock& block : oversize.blocks) {
        if (block.kind == PanelBlockKind::Image && block.image.bytes.size() > 2 * 1024 * 1024) {
            oversize_invariant = false;
        }
    }
    require(oversize_invariant, "hardening: oversize data URI never yields an oversize image");
    // Traversal, encoded traversal, and NUL all rejected.
    for (const char* src : {"../../etc/secret.png", "%2e%2e%2fsecret.png", "/tmp/a%00b.png"}) {
        const auto doc = parse_panel_html(std::string("<img src=\"") + src + "\" alt=\"alt\">");
        require(doc.blocks.size() == 1 && doc.blocks[0].kind == PanelBlockKind::Paragraph,
                std::string("hardening: path rejected: ") + src);
    }
    // Absolute path outside $HOME is confined out (alt-text degradation).
    const auto outside = parse_panel_html("<img src=\"/etc/hostname.png\" alt=\"outside\">");
    require(outside.blocks.size() == 1 && outside.blocks[0].kind == PanelBlockKind::Paragraph,
            "hardening: absolute path outside HOME rejected");
    // Relative path resolves under $HOME, not cwd.
    const auto rel = parse_panel_html("<img src=\"pics/one.png\" alt=\"rel\">");
    require(rel.blocks.size() == 1 && rel.blocks[0].kind == PanelBlockKind::Image &&
                rel.blocks[0].image.path.size() > 11 &&
                rel.blocks[0].image.path.ends_with("/pics/one.png"),
            "hardening: relative path home-resolved");
}

void test_numeric_entities_hardened() {
    const auto doc = parse_panel_html("<p>&#65; &#x42; &#xD800; &#x110000; &#99999999;</p>");
    require(doc.blocks.size() == 1, "entities: one para");
    const std::string text = runs_text(doc.blocks[0].runs);
    require(text.find('A') != std::string::npos && text.find('B') != std::string::npos,
            "entities: valid numeric entities decoded");
    require(text.find("&#xD800;") != std::string::npos, "entities: surrogate kept literal");
    require(text.find("&#x110000;") != std::string::npos, "entities: out-of-range kept literal");
    require(text.find("&#99999999;") != std::string::npos, "entities: overlong decimal kept literal");
}

void test_input_cap_and_link_validator() {
    std::string big;
    big.reserve(1600000);
    for (int i = 0; i < 200000; ++i) {
        big += "<p>x</p>";
    }
    const auto doc = parse_panel_html(big);
    require(doc.blocks.size() == 512,
            "input cap: block budget (512) binds before the 1 MiB input cap");
    require(panel_link_url_allowed("https://example.com"), "validator: https allowed");
    require(panel_link_url_allowed("mailto:a@b.test"), "validator: mailto allowed");
    require(!panel_link_url_allowed("javascript:alert(1)"), "validator: javascript rejected");
    require(!panel_link_url_allowed("file:///etc/passwd"), "validator: file rejected");
    require(!panel_link_url_allowed(""), "validator: empty rejected");
}

void test_probe_dimensions() {
    using Bytes = std::vector<std::uint8_t>;
    const auto dims = [](const Bytes& b) { return probe_panel_image_dimensions(b); };
    // PNG 20000x20000 (bomb-shaped header must be reported, gate rejects later).
    Bytes png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R',
                 0, 0, 0x4E, 0x20, 0, 0, 0x4E, 0x20};
    auto found = dims(png);
    require(found.has_value() && found->first == 20000 && found->second == 20000, "probe: PNG dims");
    // GIF 320x200.
    const Bytes gif = {'G', 'I', 'F', '8', '9', 'a', 0x40, 0x01, 0xC8, 0x00};
    found = dims(gif);
    require(found.has_value() && found->first == 320 && found->second == 200, "probe: GIF dims");
    // BMP 100 x -2 (top-down height magnitude 2).
    Bytes bmp(26, 0);
    bmp[0] = 'B';
    bmp[1] = 'M';
    bmp[18] = 100;
    bmp[22] = 0xFE;
    bmp[23] = 0xFF;
    bmp[24] = 0xFF;
    bmp[25] = 0xFF;
    found = dims(bmp);
    require(found.has_value() && found->first == 100 && found->second == 2, "probe: BMP dims");
    // JPEG with standalone RST0 before SOF0: 640x480.
    const Bytes jpg = {0xFF, 0xD8, 0xFF, 0xD0, 0xFF, 0xC0, 0x00, 0x08, 0x08,
                       0x01, 0xE0, 0x02, 0x80, 0x01};
    found = dims(jpg);
    require(found.has_value() && found->first == 640 && found->second == 480,
            "probe: JPEG SOF after standalone marker");
    // WebP VP8X 801x601.
    Bytes webp(30, 0);
    const char* riff = "RIFF";
    const char* webp_tag = "WEBP";
    const char* vp8x = "VP8X";
    std::copy(riff, riff + 4, webp.begin());
    std::copy(webp_tag, webp_tag + 4, webp.begin() + 8);
    std::copy(vp8x, vp8x + 4, webp.begin() + 12);
    webp[24] = 0x20;
    webp[25] = 0x03; // 801-1 = 0x320
    webp[27] = 0x58;
    webp[28] = 0x02; // 601-1 = 0x258
    found = dims(webp);
    require(found.has_value() && found->first == 801 && found->second == 601, "probe: VP8X dims");
    // WebP VP8 lossy 320x240.
    Bytes vp8(30, 0);
    std::copy(riff, riff + 4, vp8.begin());
    std::copy(webp_tag, webp_tag + 4, vp8.begin() + 8);
    vp8[8] = 'W';
    vp8[12] = 'V';
    vp8[13] = 'P';
    vp8[14] = '8';
    vp8[15] = ' ';
    vp8[23] = 0x9D;
    vp8[24] = 0x01;
    vp8[25] = 0x2A;
    vp8[26] = 0x40;
    vp8[27] = 0x01; // 320
    vp8[28] = 0xF0;
    vp8[29] = 0x00; // 240
    found = dims(vp8);
    require(found.has_value() && found->first == 320 && found->second == 240, "probe: VP8 dims");
    // ICO wrapping a 512x256 PNG.
    Bytes ico(22 + 24, 0);
    ico[2] = 1;
    ico[4] = 1;
    ico[22] = 0x89;
    ico[23] = 0x50;
    std::copy(png.begin(), png.begin() + 8, ico.begin() + 22);
    ico[22 + 16] = 0;
    ico[22 + 17] = 0;
    ico[22 + 18] = 0x02;
    ico[22 + 19] = 0x00; // 512
    ico[22 + 20] = 0;
    ico[22 + 21] = 0;
    ico[22 + 22] = 0x01;
    ico[22 + 23] = 0x00; // 256
    ico[14] = 24;        // dwBytesInRes (entry+8)
    ico[18] = 22;        // dwImageOffset (entry+12)
    found = dims(ico);
    require(found.has_value() && found->first == 512 && found->second == 256,
            "probe: ICO embedded PNG dims");
    // Negative: entry bytes claim 16x16 but embedded PNG is 20000x20000 —
    // the probe must report the embedded dims (gate rejects downstream).
    Bytes ico_evil(22 + 24, 0);
    ico_evil[2] = 1;
    ico_evil[4] = 1;
    ico_evil[6] = 16;
    ico_evil[7] = 16;
    ico_evil[14] = 24; // dwBytesInRes
    ico_evil[18] = 22; // dwImageOffset
    std::copy(png.begin(), png.begin() + 24, ico_evil.begin() + 22);
    found = dims(ico_evil);
    require(found.has_value() && found->first == 20000 && found->second == 20000,
            "probe: ICO reports embedded PNG dims, not entry bytes");
    // WebP VP8L 320x240 (packed 14-bit fields at offset 21).
    Bytes vp8l(32, 0);
    std::copy(riff, riff + 4, vp8l.begin());
    std::copy(webp_tag, webp_tag + 4, vp8l.begin() + 8);
    vp8l[12] = 'V';
    vp8l[13] = 'P';
    vp8l[14] = '8';
    vp8l[15] = 'L';
    vp8l[20] = 0x2F;
    const unsigned int vp8l_bits = 319u | (239u << 14);
    vp8l[21] = static_cast<std::uint8_t>(vp8l_bits & 0xFF);
    vp8l[22] = static_cast<std::uint8_t>((vp8l_bits >> 8) & 0xFF);
    vp8l[23] = static_cast<std::uint8_t>((vp8l_bits >> 16) & 0xFF);
    vp8l[24] = static_cast<std::uint8_t>((vp8l_bits >> 24) & 0xFF);
    found = dims(vp8l);
    require(found.has_value() && found->first == 320 && found->second == 240, "probe: VP8L dims");
    // Unknowns fail closed.
    require(!dims(Bytes{'h', 'e', 'l', 'l', 'o'}).has_value(), "probe: unknown rejected");
    require(!dims(Bytes{}).has_value(), "probe: empty rejected");
}

void test_image_budget() {
    std::string html;
    for (int i = 0; i < 40; ++i) {
        html += "<img src=\"data:image/png;base64,aGVsbG8=\" alt=\"a\">";
    }
    const auto doc = parse_panel_html(html);
    int images = 0;
    for (const PanelBlock& block : doc.blocks) {
        if (block.kind == PanelBlockKind::Image) {
            ++images;
        }
    }
    require(images == 32, "budget: at most 32 images per document");
}

void test_mermaid_subset() {
    const auto diagram = parse_mermaid_diagram(
        "graph LR\n"
        "%% a comment\n"
        "A[Start] --> B{Decision}\n"
        "B -- yes --> C((Done))\n"
        "B -->|no| D[Retry]\n"
        "D --> A\n"
        "subgraph Group\n"
        "E --> F\n"
        "end\n"
        "A & F --> G\n");
    require(diagram.direction == "LR", "mermaid: direction parsed");
    require(diagram.nodes.size() == 7, "mermaid: nodes deduped (A B C D E F G)");
    require(diagram.nodes[0].label == "Start", "mermaid: bracket label kept");
    require(diagram.nodes[1].label == "Decision", "mermaid: brace label kept");
    require(diagram.nodes[2].label == "Done", "mermaid: circle label kept");
    bool saw_yes = false;
    bool saw_no = false;
    bool saw_fanout = false;
    for (const PanelEdge& edge : diagram.edges) {
        if (edge.from == "B" && edge.to == "C" && edge.label == "yes") {
            saw_yes = true;
        }
        if (edge.from == "B" && edge.to == "D" && edge.label == "no") {
            saw_no = true;
        }
        if (edge.from == "F" && edge.to == "G") {
            saw_fanout = true;
        }
    }
    require(saw_yes, "mermaid: -- label --> edge label");
    require(saw_no, "mermaid: -->|label| edge label");
    require(saw_fanout, "mermaid: & fan-out source");
    const auto bare = parse_mermaid_diagram("A\n");
    require(bare.nodes.size() == 1 && bare.nodes[0].label == "A" && bare.direction == "TD",
            "mermaid: bare node with default direction");
}

void test_json_document_builder() {
    const auto parsed = JsonValue::parse(
        R"({"title":"Dash","blocks":[
          {"kind":"heading","level":9,"text":"Head"},
          {"kind":"paragraph","text":"Some **bold** text"},
          {"kind":"chart","chart_type":"bar","title":"Sales","categories":["Q1","Q2"],
           "series":[{"label":"2025","values":[3,7]},{"label":"bad","values":["x"]}]},
          {"kind":"diagram","nodes":[{"id":"a","label":"Alpha","subtitle":"alpha line"},{"id":"b"}],
           "edges":[{"from":"a","to":"b","label":"go"},{"from":"b","to":"c"}]},
          {"kind":"mermaid","source":"graph TD\nX --> Y"},
          {"kind":"bogus","text":"skip me"},
          {"kind":"image","src":"https://evil.test/x.png","alt":"remote"},
          {"kind":"chart","chart_type":"scatter","series":[{"label":"s","values":[1]}]}
        ]})");
    require(parsed.has_value(), "json: parses");
    const auto doc = panel_document_from_json(*parsed);
    require(doc.has_value() && doc->title == "Dash", "json: root shape + title");
    require(doc->blocks.size() == 6, "json: unknown/bad blocks skipped (heading,para,chart,diagram,mermaid,image)");
    require(doc->blocks[0].kind == PanelBlockKind::Heading && doc->blocks[0].level == 6,
            "json: heading level clamped");
    require(doc->blocks[2].kind == PanelBlockKind::Chart && doc->blocks[2].chart.series.size() == 1 &&
                doc->blocks[2].chart.series[0].values == std::vector<double>{3, 7},
            "json: chart series filtered to numeric");
    require(doc->blocks[3].kind == PanelBlockKind::Diagram && doc->blocks[3].diagram.nodes.size() == 3 &&
                doc->blocks[3].diagram.edges.size() == 2,
            "json: diagram implicit endpoint node");
    require(doc->blocks[3].diagram.nodes[0].subtitle == "alpha line",
            "json: diagram node subtitle parsed");
    require(doc->blocks[4].kind == PanelBlockKind::Diagram && doc->blocks[4].diagram.nodes.size() == 2,
            "json: mermaid block");
    require(doc->blocks[5].kind == PanelBlockKind::Image &&
                doc->blocks[5].image.remote_url == "https://evil.test/x.png" &&
                doc->blocks[5].image.alt == "remote",
            "json: remote image kept as fetched-url image (owner 12-13w)");
    require(!panel_document_from_json(JsonValue::parse("[1,2]").value()).has_value(),
            "json: non-object root rejected");
    require(!panel_document_from_json(JsonValue::parse(R"({"title":"x"})").value()).has_value(),
            "json: missing blocks rejected");
    {
        const std::string markup =
            panel_md_to_pango_markup("x <b>inj</b> **yes** `tc`");
        require(markup.find("&lt;b&gt;") != std::string::npos &&
                    markup.find("<b>yes</b>") != std::string::npos &&
                    markup.find("<tt>tc</tt>") != std::string::npos,
                "markup: escapes literals, wraps emphasis");
    }
    {
        const auto card_parsed = JsonValue::parse(
            R"({"blocks":[{"kind":"card","title":"Heads up","text":"Body **b** text"}]})");
        require(card_parsed.has_value(), "json card: parses");
        const auto card_doc = panel_document_from_json(*card_parsed);
        require(card_doc.has_value() && card_doc->blocks.size() == 1 &&
                    card_doc->blocks[0].kind == PanelBlockKind::Card &&
                    card_doc->blocks[0].card_title == "Heads up" &&
                    runs_text(card_doc->blocks[0].runs) == "Body b text",
                "json card: title + runs");
    }
}

void test_builder_caps_and_quotes() {
    // Chart: values truncated at 256, non-finite series rejected wholesale.
    JsonValue::Array values;
    for (int i = 0; i < 300; ++i) {
        values.emplace_back(1.0);
    }
    JsonValue::Object good_series{{"label", JsonValue("s")}, {"values", JsonValue(values)}};
    JsonValue::Object inf_series{{"label", JsonValue("inf")},
                                 {"values", JsonValue(JsonValue::Array{JsonValue(
                                     std::numeric_limits<double>::infinity())})}};
    const JsonValue chart_root(JsonValue::Object{
        {"blocks",
         JsonValue(JsonValue::Array{JsonValue(JsonValue::Object{
             {"kind", JsonValue("chart")},
             {"chart_type", JsonValue("bar")},
             {"categories", JsonValue(JsonValue::Array{JsonValue("a")})},
             {"series", JsonValue(JsonValue::Array{JsonValue(good_series), JsonValue(inf_series)})},
         })})}});
    const auto chart_doc = panel_document_from_json(chart_root);
    require(chart_doc.has_value() && chart_doc->blocks.size() == 1 &&
                chart_doc->blocks[0].chart.series.size() == 1 &&
                chart_doc->blocks[0].chart.series[0].values.size() == 256,
            "caps: chart values truncated at 256, non-finite series dropped");
    // Diagram: node cap at 256.
    std::string nodes;
    for (int i = 0; i < 300; ++i) {
        nodes += (i == 0 ? "" : ",") + std::string{"{\"id\":\"n"} + std::to_string(i) + "\"}";
    }
    const auto diagram_doc = panel_document_from_json(
        JsonValue::parse("{\"blocks\":[{\"kind\":\"diagram\",\"nodes\":[" + nodes + "]}]}").value());
    require(diagram_doc.has_value() && diagram_doc->blocks.size() == 1 &&
                diagram_doc->blocks[0].diagram.nodes.size() == 256,
            "caps: diagram nodes truncated at 256");
    // Mermaid quoted labels keep their punctuation.
    const auto diagram = parse_mermaid_diagram("graph TD\nA[\"x;y\"] --> B[\"100%%\"]\n");
    require(diagram.nodes.size() == 2 && diagram.nodes[0].label == "x;y" &&
                diagram.nodes[1].label == "100%%" && diagram.edges.size() == 1,
            "mermaid: quoted semicolons/percents preserved");
}

void test_aggregate_budgets_and_quotes() {
    // Markdown table aggregate: 5000 rows -> cells capped at 4096 total.
    std::string md = "| a |\n| --- |\n";
    for (int i = 0; i < 5000; ++i) {
        md += "| 1 |\n";
    }
    const auto md_doc = parse_panel_markdown(md);
    std::size_t cells = 0;
    for (const PanelBlock& block : md_doc.blocks) {
        for (const auto& row : block.rows) {
            cells += row.size();
        }
    }
    require(cells <= 4096, "aggregate: markdown table cells capped");
    // Apostrophe in unquoted mermaid label does not swallow the edge.
    const auto apostrophe = parse_mermaid_diagram("graph TD\nA[don't] --> B\n");
    require(apostrophe.nodes.size() == 2 && apostrophe.edges.size() == 1 &&
                apostrophe.nodes[0].label == "don't",
            "mermaid: apostrophe in unquoted label");
    // Escaped quote inside quoted label: ';' stays inside the label.
    const auto escaped = parse_mermaid_diagram("graph TD\nA[\"a\\\";b\"] --> B\n");
    require(escaped.nodes.size() == 2 && escaped.edges.size() == 1,
            "mermaid: escaped quote does not split statement");
    // L-05: diagram aggregate budget across blocks (4096 nodes).
    // 17 blocks x 255 nodes = 4335 > cap; block 17 keeps 16 nodes with
    // endpoint filtering, block 18 (room exhausted) degrades to title.
    std::string diagram_json = "{\"blocks\":[";
    for (int b = 0; b < 17; ++b) {
        if (b > 0) diagram_json += ",";
        diagram_json += "{\"kind\":\"diagram\",\"title\":\"D" + std::to_string(b) +
                        "\",\"nodes\":[";
        for (int i = 0; i < 255; ++i) {
            if (i > 0) diagram_json += ",";
            diagram_json += "{\"id\":\"b" + std::to_string(b) + "n" + std::to_string(i) + "\"}";
        }
        diagram_json += "],\"edges\":[";
        for (int i = 0; i < 254; ++i) {
            if (i > 0) diagram_json += ",";
            diagram_json += "{\"from\":\"b" + std::to_string(b) + "n" + std::to_string(i) +
                            "\",\"to\":\"b" + std::to_string(b) + "n" + std::to_string(i + 1) + "\"}";
        }
        diagram_json += "]}";
    }
    diagram_json += ",{\"kind\":\"diagram\",\"title\":\"OverflowDiagram\","
                    "\"nodes\":[{\"id\":\"x1\"},{\"id\":\"x2\"}]}";
    diagram_json += "]}";
    const auto agg_doc = panel_document_from_json(JsonValue::parse(diagram_json).value());
    require(agg_doc.has_value(), "aggregate diagrams: parses");
    std::size_t total_nodes = 0;
    for (const PanelBlock& block : agg_doc->blocks) {
        if (block.kind == PanelBlockKind::Diagram) {
            total_nodes += block.diagram.nodes.size();
        }
    }
    require(total_nodes == 4096, "aggregate: diagram nodes capped at 4096");
    const PanelBlock& partial = agg_doc->blocks[16];
    require(partial.kind == PanelBlockKind::Diagram && partial.diagram.nodes.size() == 16,
            "aggregate: partial block truncated to remaining room");
    require(partial.diagram.edges.size() == 15,
            "aggregate: edges to truncated nodes dropped");
    for (const PanelEdge& edge : partial.diagram.edges) {
        require(edge.to.find("n16") == std::string::npos &&
                    edge.from.find("n16") == std::string::npos,
                "aggregate: kept edges stay within kept nodes");
    }
    require(agg_doc->blocks.size() == 18 &&
                agg_doc->blocks[17].kind == PanelBlockKind::Paragraph &&
                runs_text(agg_doc->blocks[17].runs) == "OverflowDiagram",
            "aggregate: emptied diagram degrades to title text");
}

void test_aggregate_budgets_and_layers() {
    // Repeated mini markdown tables: total block count capped at 512.
    std::string md;
    for (int i = 0; i < 5000; ++i) {
        md += "|a|\n|-|\n";
    }
    const auto md_doc = parse_panel_markdown(md);
    require(md_doc.blocks.size() <= 512, "aggregate: markdown block cap");
    // Single huge markdown row: retained row respects the 16-cell cap.
    std::string wide = "|";
    for (int i = 0; i < 5000; ++i) {
        wide += "1|";
    }
    wide += "\n|---|\n";
    const auto wide_doc = parse_panel_markdown(wide);
    require(!wide_doc.blocks.empty() && wide_doc.blocks[0].kind == PanelBlockKind::Table &&
                !wide_doc.blocks[0].rows.empty() && wide_doc.blocks[0].rows[0].size() <= 16,
            "aggregate: markdown row cell cap at parse time");
    // 64-layer chain layers exactly; cycle stays bounded.
    PanelDiagram chain;
    for (int i = 0; i < 64; ++i) {
        chain.nodes.push_back(PanelNode{"n" + std::to_string(i), "n" + std::to_string(i), ""});
    }
    for (int i = 0; i < 63; ++i) {
        chain.edges.push_back(
            PanelEdge{"n" + std::to_string(i), "n" + std::to_string(i + 1), ""});
    }
    const auto chain_layout = panel_diagram_layers(chain);
    require(chain_layout.layer_count == 64, "layers: 64-chain");
    PanelDiagram cyclic;
    cyclic.nodes = {PanelNode{"a", "a", ""}, PanelNode{"b", "b", ""}, PanelNode{"c", "c", ""}};
    cyclic.edges = {PanelEdge{"a", "b", ""}, PanelEdge{"b", "a", ""}, PanelEdge{"b", "c", ""}};
    const auto cyclic_layout = panel_diagram_layers(cyclic);
    require(cyclic_layout.layer_count <= 3, "layers: cycle sinks bounded");
}

} // namespace

int main() {
    test_trim_edges_keeps_content();
    test_html_basic_styles_and_entities();
    test_html_strip_tags_and_attrs();
    test_html_links_and_images_policy();
    test_html_structure_blocks();
    test_html_malformed_tolerated();
    test_markdown_blocks_and_inline();
    test_markdown_fence_and_table();
    test_markdown_images_and_bad_links();
    test_bad_data_uri_dropped();
    test_unquoted_attributes();
    test_image_policy_hardening();
    test_numeric_entities_hardened();
    test_input_cap_and_link_validator();
    test_probe_dimensions();
    test_image_budget();
    test_mermaid_subset();
    test_json_document_builder();
    test_builder_caps_and_quotes();
    test_aggregate_budgets_and_quotes();
    test_aggregate_budgets_and_layers();
    std::cout << "PanelDocument tests passed (" << g_checks << " checks)\n";
    return 0;
}
