#!/usr/bin/env python3

from dataclasses import dataclass

JS_CHECKSUM_COUNT = 4096
FNV1A_OFFSET = 0x811C9DC5
FNV1A_PRIME = 0x01000193
MASK_32 = 0xFFFFFFFF


@dataclass(frozen=True)
class PageSpec:
    name: str
    html: str
    expected_text: str
    match_mode: str


def compute_js_checksum(count: int = JS_CHECKSUM_COUNT) -> str:
    assert 0 < count <= 65536, f"checksum count out of bounds: {count}"
    acc = FNV1A_OFFSET
    for index in range(count):
        acc ^= (index * 31 + 17) & 0xFF
        acc = (acc * FNV1A_PRIME) & MASK_32
    return f"{acc:08x}"


def generate_pages() -> tuple[PageSpec, ...]:
    checksum = compute_js_checksum(JS_CHECKSUM_COUNT)

    text_lines = (
        "FerrionOS Ladybird Host Reference",
        "Plain text rendering and UTF-8 punctuation: alpha -- beta.",
        "Line three verifies deterministic innerText output.",
    )
    text_html = (
        "<!DOCTYPE html>\n"
        "<html lang=\"en\"><head><meta charset=\"utf-8\"><title>Text</title>"
        "<style>"
        "body{margin:32px;background:#faf8f5;color:#1b1f24;font-family:Liberation Sans,sans-serif;font-size:20px;line-height:1.5;}"
        ".title{font-size:28px;font-weight:700;color:#163a6b;margin-bottom:12px;}"
        "</style></head><body>"
        f"<div class=\"title\">{text_lines[0]}</div>"
        f"<div>{text_lines[1]}</div>"
        f"<div>{text_lines[2]}</div>"
        "</body></html>\n"
    )

    css_lines = (
        "CSS Layout Grid Reference",
        "Card Alpha 120px",
        "Card Beta 240px",
        "Card Gamma 360px",
    )
    css_html = (
        "<!DOCTYPE html>\n"
        "<html lang=\"en\"><head><meta charset=\"utf-8\"><title>CSS Layout</title>"
        "<style>"
        "body{margin:24px;background:#f4f1ea;color:#111111;font-family:Liberation Sans,sans-serif;}"
        ".hdr{font-size:24px;font-weight:700;margin-bottom:18px;color:#1d2b3a;}"
        ".grid{display:grid;grid-template-columns:repeat(3,1fr);gap:16px;}"
        ".card{padding:24px;border-radius:8px;color:#ffffff;font-size:18px;font-weight:600;}"
        ".a{background:#1a4b8c;}"
        ".b{background:#c94a29;}"
        ".c{background:#2d7a46;}"
        "</style></head><body>"
        f"<div class=\"hdr\">{css_lines[0]}</div>"
        "<div class=\"grid\">"
        f"<div class=\"card a\">{css_lines[1]}</div>"
        f"<div class=\"card b\">{css_lines[2]}</div>"
        f"<div class=\"card c\">{css_lines[3]}</div>"
        "</div>"
        "</body></html>\n"
    )

    js_lines = (
        "JavaScript Interpreter Checksum",
        f"COUNT={JS_CHECKSUM_COUNT}",
        f"CHECKSUM={checksum}",
    )
    js_html = (
        "<!DOCTYPE html>\n"
        "<html lang=\"en\"><head><meta charset=\"utf-8\"><title>JS Checksum</title>"
        "<style>"
        "body{margin:28px;background:#101820;color:#e6edf3;font-family:Liberation Sans,sans-serif;font-size:20px;}"
        ".badge{display:inline-block;padding:12px 18px;background:#1f6feb;color:#ffffff;border-radius:6px;margin-top:12px;}"
        "</style></head><body>"
        f"<div>{js_lines[0]}</div>"
        f"<div id=\"count\">PENDING</div>"
        "<div id=\"checksum\" class=\"badge\">PENDING</div>"
        "<script>"
        f"var n={JS_CHECKSUM_COUNT};"
        f"var acc={FNV1A_OFFSET}>>>0;"
        "for(var i=0;i<n;i++){"
        "acc=(acc^((i*31+17)&255))>>>0;"
        f"acc=Math.imul(acc,{FNV1A_PRIME})>>>0;"
        "}"
        "var hex=acc.toString(16).padStart(8,'0');"
        "document.getElementById('count').textContent='COUNT='+n;"
        "document.getElementById('checksum').textContent='CHECKSUM='+hex;"
        "</script></body></html>\n"
    )

    return (
        PageSpec("text", text_html, "\n".join(text_lines), "exact"),
        PageSpec("css-layout", css_html, "\n".join(css_lines), "exact"),
        PageSpec("js-checksum", js_html, "\n".join(js_lines), "exact"),
    )


EXAMPLE_COM_URL = "https://example.com/"
EXAMPLE_COM_REQUIRED_TEXT = "This domain is for use in documentation examples"
