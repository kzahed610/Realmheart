#include "services/companion/PanelDocument.hpp"

#include <cstdlib>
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
    const auto doc = parse_panel_html(
        "<p><a href=\"https://example.com/x\">good</a> <a href=\"javascript:alert(1)\">bad</a></p>"
        "<img src=\"https://evil.test/px.png\" alt=\"remote alt\">"
        "<img src=\"data:image/png;base64,aGVsbG8=\" alt=\"tiny\">"
        "<img src=\"file:///home/user/pic%20one.png\" alt=\"local\">");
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
    require(local_img != nullptr && local_img->image.path == "/home/user/pic one.png",
            "html policy: file:// path stripped + percent-decoded");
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
    const auto doc = parse_panel_markdown(
        "![local](/tmp/pic.png)\n\n"
        "![remote](https://evil.test/x.png)\n\n"
        "Text [bad](javascript:alert(1)) end.\n");
    require(doc.blocks.size() == 3, "md images: image block, alt para, text para");
    const PanelBlock* img = block_at(doc, 0);
    require(img != nullptr && img->kind == PanelBlockKind::Image && img->image.path == "/tmp/pic.png",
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
    const auto doc = parse_panel_html(
        "<p><a href=https://example.com/x>u</a></p>"
        "<img src=/tmp/x.png alt=y>"
        "<img src=/tmp/z.png/>");
    require(doc.blocks.size() == 3, "unquoted: para + 2 images");
    bool saw_link = false;
    for (const PanelRun& run : doc.blocks[0].runs) {
        if (run.text == "u") {
            saw_link = run.link_url == "https://example.com/x";
        }
    }
    require(saw_link, "unquoted: href with slashes kept whole");
    require(doc.blocks[1].kind == PanelBlockKind::Image && doc.blocks[1].image.path == "/tmp/x.png",
            "unquoted: absolute src kept");
    require(doc.blocks[2].kind == PanelBlockKind::Image && doc.blocks[2].image.path == "/tmp/z.png",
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
    require(doc.blocks.size() > 100000 && doc.blocks.size() < 140000,
            "input cap: only the first 1 MiB is parsed");
    require(panel_link_url_allowed("https://example.com"), "validator: https allowed");
    require(panel_link_url_allowed("mailto:a@b.test"), "validator: mailto allowed");
    require(!panel_link_url_allowed("javascript:alert(1)"), "validator: javascript rejected");
    require(!panel_link_url_allowed("file:///etc/passwd"), "validator: file rejected");
    require(!panel_link_url_allowed(""), "validator: empty rejected");
}

} // namespace

int main() {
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
    std::cout << "PanelDocument tests passed (" << g_checks << " checks)\n";
    return 0;
}
