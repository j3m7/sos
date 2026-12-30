// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_html.c: HTML to text for display (docs/design/email-mime.md §6). Every vector
// is fed whole and in pieces of every size, which must give the same text.

#include <string.h>

#include "proto/mime.h"

#include "test.h"

typedef struct {
    char buf[4096];
    size_t n;
    bool overflow;
} sink_t;

static void sink(void *arg, const uint8_t *bytes, size_t n) {
    sink_t *s = arg;
    CHECK(n >= 1);
    if (s->n + n >= sizeof(s->buf)) {
        s->overflow = true;
        return;
    }
    memcpy(s->buf + s->n, bytes, n);
    s->n += n;
    s->buf[s->n] = '\0';
}

static void html(const char *in, size_t len, size_t piece, sink_t *s) {
    mime_html_t h;
    memset(s, 0, sizeof(*s));
    mime_html_init(&h);
    for (size_t i = 0; i < len; i += piece)
        mime_html_feed(&h, (const uint8_t *)in + i, len - i < piece ? len - i : piece, sink, s);
    mime_html_end(&h, sink, s);
}

// `in` (of `len` bytes) gives `want` in pieces of every size, and no more than its own length.
static bool check_n(const char *in, size_t len, const char *want) {
    static sink_t s;
    bool ok = true;
    for (size_t piece = 1; piece <= (len ? len : 1); piece++) {
        html(in, len, piece, &s);
        if (s.overflow || strcmp(s.buf, want) || s.n > len) {
            fprintf(stderr, "in [%s] piece %zu: got [%s], want [%s]\n", in, piece, s.buf, want);
            ok = false;
            break;
        }
    }
    return ok;
}

static bool check(const char *in, const char *want) {
    return check_n(in, strlen(in), want);
}

TEST(text) {
    CHECK(check("", ""));
    CHECK(check("plain", "plain"));
    CHECK(check("  a \n\t b  \r\n", "a b"));
    CHECK(check("<p>Hello <b>world</b></p><p>Second</p>", "Hello world\n\nSecond"));
    CHECK(check("caf\xc3\xa9 \xe2\x82\xac", "caf\xc3\xa9 \xe2\x82\xac"));     // UTF-8 as is
    CHECK(check("a\x01\x1b[31mb\x7f", "a [31mb"));                            // controls: blanks
    CHECK_EQ(check_n("a\0b", 3, "a b"), 1);
}

TEST(blocks) {
    CHECK(check("a<br>b<br/><br >c", "a\nb\n\nc"));
    CHECK(check("a<br><br><br><br>b", "a\n\nb"));                    // one blank line at most
    CHECK(check("<p><p><br>x<br><br><p> </p>", "x"));                // leading, trailing trimmed
    CHECK(check("<h1>T</h1>body<blockquote>q</blockquote>", "T\n\nbody\n\nq"));
    CHECK(check("a<div>b</div>c<DIV class=x>d", "a\nb\nc\nd"));
    CHECK(check("a<span>b</span>c", "abc"));
    CHECK(check("a <p> b </p> c", "a\n\nb\n\nc"));                   // no blank around breaks
    CHECK(check("<ul><li>one</li><li>two</li></ul>after", "- one\n- two\nafter"));
    CHECK(check("<ol><li>a<ul><li>b</ul></ol>", "- a\n- b"));
    CHECK(check("<table><tr><td>a</td><td>b</td></tr><tr><th>c</th></tr></table>x",
                "a b\nc\n\nx"));
    CHECK(check("<h7>x</h7>y<hr>z", "xy\nz"));
}

TEST(pre) {
    CHECK(check("<pre>a  b\n  c\n\n\n\nd</pre>e  f", "a  b\n  c\n\nd\ne f"));
    CHECK(check("<pre>a\r\nb\tc</pre>", "a\nb c"));
    CHECK(check("x<PRE>\n y</PRE>", "x\n y"));
    CHECK(check("<pre>\n\na</pre>", "a"));
    CHECK(check("x<pre>\n\na</pre>", "x\n\na"));
}

TEST(dropped) {
    CHECK(check("<head><title>T</title><style>p{}</style></head><body>B<script>if(a<b)x='</p>'"
                "</script>C", "BC"));
    CHECK(check("a<SCRIPT type=x>b</scripty>c</SCRIPT >d", "ad"));
    CHECK(check("a<style>b</style>c<script>x</script/>d", "acd"));
    CHECK(check("a<script>x", "a"));                     // no end tag: to the end
    CHECK(check("a<style>x</styl", "a"));
    CHECK(check("<head><title>T</title><BODY bgcolor=x>Hi", "Hi"));   // head ends at body
    CHECK(check("<html><head>x", ""));
    CHECK(check("a<script>x</script", "a"));
    CHECK(check("a<!-- <p>b</p> -->c", "ac"));
    CHECK(check("a<!-- x --->b<!---->c", "abc"));
    CHECK(check("a<!-- -- > still -->b", "ab"));
    CHECK(check("a<!-- never", "a"));
    CHECK(check("<!DOCTYPE html>x<!x>y<?xml version='1.0'?>z", "xyz"));
    CHECK(check("<!--[if mso]><table><tr><td><![endif]-->x", "x"));
}

TEST(links) {
    CHECK(check("<a href=\"http://e.com/?a=1&amp;b=2\">here</a>.",
                "here <http://e.com/?a=1&b=2>."));
    CHECK(check("<A HREF='u v' class=x>t</A>", "t <uv>"));          // blanks dropped
    CHECK(check("<a href=http://x>t</a>", "t <http://x>"));
    CHECK(check("<a class=b href = 'u' >t</a>", "t <u>"));
    CHECK(check("<a name=x>t</a>", "t"));
    CHECK(check("<a href=\"\">t</a>", "t"));
    CHECK(check("<a href=\"u\">t", "t <u>"));                         // left open
    CHECK(check("<a href=a>x<a href=b>y</a>", "x <a>y <b>"));
    CHECK(check("<a href=\"a>b\">t</a>", "t <a>b>"));
    CHECK(check("<a href=\"&#x68;&lt;&#65&nbsp;&foo;&amp\">t</a>", "t <h<A&foo;&amp>"));
    CHECK(check("<p>see <a href=\"u\"><img src=x></a></p>", "see <u>"));
    CHECK(check("<link href=u><area href=v>x", "x"));
    CHECK(check("<a href=u>t</a href=v>", "t <u>"));
    CHECK(check("<a href=\"u\"", ""));

    // Cut to MIME_HTML_URL_MAX bytes, never in a character.
    static char in[400], want[400];
    char url[300];
    memset(url, 'a', 250);
    url[250] = '\0';
    snprintf(in, sizeof(in), "<a href=%s>t</a>", url);
    url[MIME_HTML_URL_MAX] = '\0';
    snprintf(want, sizeof(want), "t <%s>", url);
    CHECK(check(in, want));
    memset(url, 'a', MIME_HTML_URL_MAX - 1);
    memcpy(url + MIME_HTML_URL_MAX - 1, "\xc3\xa9xyz", 6);
    snprintf(in, sizeof(in), "<a href=%s>t</a>", url);
    url[MIME_HTML_URL_MAX - 1] = '\0';
    snprintf(want, sizeof(want), "t <%s>", url);
    CHECK(check(in, want));
    memset(url, 'a', MIME_HTML_URL_MAX - 2);
    memcpy(url + MIME_HTML_URL_MAX - 2, "\xc3\xa9xyz", 6);         // fits exactly, then cut
    snprintf(in, sizeof(in), "<a href=%s>t</a>", url);
    url[MIME_HTML_URL_MAX] = '\0';
    snprintf(want, sizeof(want), "t <%s>", url);
    CHECK(check(in, want));
}

TEST(entities) {
    CHECK(check("&amp;&lt;&gt;&quot;&apos;", "&<>\"'"));
    CHECK(check("&copy; &eacute;&Eacute;&hellip;&euro;", "\xc2\xa9 \xc3\xa9\xc3\x89"
                "\xe2\x80\xa6\xe2\x82\xac"));
    CHECK(check("&#65;&#x42;&#X43;&#0067;", "ABCC"));
    CHECK(check("&#0;|&#xD800;|&#x110000;|&#9999999;|&#1;|&#127;",
                "\xef\xbf\xbd|\xef\xbf\xbd|\xef\xbf\xbd|\xef\xbf\xbd|\xef\xbf\xbd|\xef\xbf\xbd"));
    CHECK(check("&#150;&#129;&#x80;", "\xe2\x80\x93\xef\xbf\xbd\xe2\x82\xac"));  // Windows-1252
    CHECK(check("&#x1F600;", "\xf0\x9f\x98\x80"));
    CHECK(check("&#65x &#x41g &#66", "Ax Ag B"));            // numeric: ';' optional
    CHECK(check("&amp x &copy=2 &amp", "&amp x &copy=2 &amp"));   // named: ';' needed
    CHECK(check("&foo; a & b &; &#; &#x; &#a;", "&foo; a & b &; &#; &#x; &#a;"));
    CHECK(check("&&amp;&", "&&&"));
    CHECK(check("&abcdefghijklmnop; &#00000000000065;", "&abcdefghijklmnop; &#00000000000065;"));
    CHECK(check("a&nbsp;&nbsp; &ensp;b", "a b"));            // wide blanks collapse
    CHECK(check("<pre>a&nbsp;&nbsp;b</pre>", "a  b"));
    CHECK(check("x&zwnj;&shy;&lrm;y", "xy"));
    CHECK(check("a&#9;&#10;&#13;b&#32;", "a b"));
    CHECK(check("&lt;p&gt;", "<p>"));                        // decoded, not a tag
    CHECK(check("&AMP; &Amp;", "&AMP; &Amp;"));              // names are case-sensitive
}

// Every name in the table (so it's sorted for the binary search, and each maps right).
TEST(entity_table) {
    static const struct {
        const char *name, *utf8;
    } all[] = {
        {"AElig", "\xc3\x86"}, {"Aacute", "\xc3\x81"}, {"Acirc", "\xc3\x82"},
        {"Agrave", "\xc3\x80"}, {"Aring", "\xc3\x85"}, {"Atilde", "\xc3\x83"},
        {"Auml", "\xc3\x84"}, {"Ccedil", "\xc3\x87"}, {"ETH", "\xc3\x90"}, {"Eacute", "\xc3\x89"},
        {"Ecirc", "\xc3\x8a"}, {"Egrave", "\xc3\x88"}, {"Euml", "\xc3\x8b"},
        {"Iacute", "\xc3\x8d"}, {"Icirc", "\xc3\x8e"}, {"Igrave", "\xc3\x8c"},
        {"Iuml", "\xc3\x8f"}, {"Ntilde", "\xc3\x91"}, {"OElig", "\xc5\x92"},
        {"Oacute", "\xc3\x93"}, {"Ocirc", "\xc3\x94"}, {"Ograve", "\xc3\x92"},
        {"Oslash", "\xc3\x98"}, {"Otilde", "\xc3\x95"}, {"Ouml", "\xc3\x96"},
        {"Scaron", "\xc5\xa0"}, {"THORN", "\xc3\x9e"}, {"Uacute", "\xc3\x9a"},
        {"Ucirc", "\xc3\x9b"}, {"Ugrave", "\xc3\x99"}, {"Uuml", "\xc3\x9c"},
        {"Yacute", "\xc3\x9d"}, {"Yuml", "\xc5\xb8"}, {"aacute", "\xc3\xa1"},
        {"acirc", "\xc3\xa2"}, {"acute", "\xc2\xb4"}, {"aelig", "\xc3\xa6"},
        {"agrave", "\xc3\xa0"}, {"amp", "&"}, {"apos", "'"}, {"aring", "\xc3\xa5"},
        {"atilde", "\xc3\xa3"}, {"auml", "\xc3\xa4"}, {"bdquo", "\xe2\x80\x9e"},
        {"brvbar", "\xc2\xa6"}, {"bull", "\xe2\x80\xa2"}, {"ccedil", "\xc3\xa7"},
        {"cedil", "\xc2\xb8"}, {"cent", "\xc2\xa2"}, {"copy", "\xc2\xa9"}, {"curren", "\xc2\xa4"},
        {"dagger", "\xe2\x80\xa0"}, {"deg", "\xc2\xb0"}, {"divide", "\xc3\xb7"},
        {"eacute", "\xc3\xa9"}, {"ecirc", "\xc3\xaa"}, {"egrave", "\xc3\xa8"}, {"emsp", " "},
        {"ensp", " "}, {"eth", "\xc3\xb0"}, {"euml", "\xc3\xab"}, {"euro", "\xe2\x82\xac"},
        {"frac12", "\xc2\xbd"}, {"frac14", "\xc2\xbc"}, {"frac34", "\xc2\xbe"}, {"gt", ">"},
        {"hellip", "\xe2\x80\xa6"}, {"iacute", "\xc3\xad"}, {"icirc", "\xc3\xae"},
        {"iexcl", "\xc2\xa1"}, {"igrave", "\xc3\xac"}, {"iquest", "\xc2\xbf"},
        {"iuml", "\xc3\xaf"}, {"laquo", "\xc2\xab"}, {"ldquo", "\xe2\x80\x9c"}, {"lrm", ""},
        {"lsquo", "\xe2\x80\x98"}, {"lt", "<"}, {"macr", "\xc2\xaf"}, {"mdash", "\xe2\x80\x94"},
        {"micro", "\xc2\xb5"}, {"middot", "\xc2\xb7"}, {"nbsp", " "}, {"ndash", "\xe2\x80\x93"},
        {"not", "\xc2\xac"}, {"ntilde", "\xc3\xb1"}, {"oacute", "\xc3\xb3"}, {"ocirc", "\xc3\xb4"},
        {"oelig", "\xc5\x93"}, {"ograve", "\xc3\xb2"}, {"ordf", "\xc2\xaa"}, {"ordm", "\xc2\xba"},
        {"oslash", "\xc3\xb8"}, {"otilde", "\xc3\xb5"}, {"ouml", "\xc3\xb6"}, {"para", "\xc2\xb6"},
        {"plusmn", "\xc2\xb1"}, {"pound", "\xc2\xa3"}, {"quot", "\""}, {"raquo", "\xc2\xbb"},
        {"rdquo", "\xe2\x80\x9d"}, {"reg", "\xc2\xae"}, {"rlm", ""}, {"rsquo", "\xe2\x80\x99"},
        {"sbquo", "\xe2\x80\x9a"}, {"scaron", "\xc5\xa1"}, {"sect", "\xc2\xa7"}, {"shy", ""},
        {"sup1", "\xc2\xb9"}, {"sup2", "\xc2\xb2"}, {"sup3", "\xc2\xb3"}, {"szlig", "\xc3\x9f"},
        {"thinsp", " "}, {"thorn", "\xc3\xbe"}, {"times", "\xc3\x97"}, {"trade", "\xe2\x84\xa2"},
        {"uacute", "\xc3\xba"}, {"ucirc", "\xc3\xbb"}, {"ugrave", "\xc3\xb9"}, {"uml", "\xc2\xa8"},
        {"uuml", "\xc3\xbc"}, {"yacute", "\xc3\xbd"}, {"yen", "\xc2\xa5"}, {"yuml", "\xc3\xbf"},
        {"zwj", ""}, {"zwnj", ""},
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        char in[32], want[32];
        snprintf(in, sizeof(in), "&lt;&%s;&gt;", all[i].name);    // between two characters
        snprintf(want, sizeof(want), "<%s>", all[i].utf8);
        CHECK(check(in, want));
    }
    CHECK_EQ(sizeof(all) / sizeof(all[0]), 126);
}

TEST(broken) {
    CHECK(check("a < b", "a < b"));
    CHECK(check("1<2 and 3>2", "1<2 and 3>2"));
    CHECK(check("a<b", "a"));                                // a tag cut by the end: dropped
    CHECK(check("a<", "a<"));
    CHECK(check("a</", "a</"));
    CHECK(check("x</ y", "x</ y"));
    CHECK(check("x</>y", "xy"));
    CHECK(check("<<b>>", "<>"));
    CHECK(check("<p class=\"a>b\" id='c>d'>x</p>", "x"));     // '>' in a quoted value
    CHECK(check("<p class=\"never closed>x", ""));
    CHECK(check("<averyveryverylongtagname>x</averyveryverylongtagname>y", "xy"));
    CHECK(check("<a averyveryverylongattribute=1 href=u>t</a>", "t <u>"));
    CHECK(check("<a hrefx=u>t</a><a xhref=u>s</a>", "ts"));
    CHECK(check("<p/><br/>x<img src=\"a.png\" />y", "xy"));
}

TEST(newsletter) {
    static const char page[] =
        "<!DOCTYPE html>\r\n<html><head><meta charset=\"utf-8\">\r\n"
        "<title>Weekly</title>\r\n<style>td { color: red; }</style></head>\r\n"
        "<body><div style=\"display:none\">Preview text&zwnj;&nbsp;&zwnj;&nbsp;</div>\r\n"
        "<table width=\"100%\"><tr><td>\r\n"
        "  <table><tr><td><h1>This week</h1></td></tr>\r\n"
        "  <tr><td><p>Hi Ann,</p><p>Three   things:</p>\r\n"
        "  <ul><li>Caf&eacute; opens</li><li><a href=\"https://e.com/a?x=1&amp;y=2\">Read"
        " more</a></li></ul></td></tr></table>\r\n"
        "</td></tr></table>\r\n<!-- tracking --><img src=\"https://t.e.com/p.gif\">\r\n"
        "<p style=\"font-size:10px\">&copy; 2026 E &mdash; <a href='https://e.com/u'>"
        "Unsubscribe</a></p></body></html>\r\n";
    CHECK(check(page,
                "Preview text\n"
                "\n"
                "This week\n"
                "\n"
                "Hi Ann,\n"
                "\n"
                "Three things:\n"
                "\n"
                "- Caf\xc3\xa9 opens\n"
                "- Read more <https://e.com/a?x=1&y=2>\n"
                "\n"
                "\xc2\xa9 2026 E \xe2\x80\x94 Unsubscribe <https://e.com/u>"));
}

TEST(reuse) {
    // mime_html_end() leaves the state ready for the next part.
    mime_html_t h;
    static sink_t s;
    memset(&s, 0, sizeof(s));
    mime_html_init(&h);
    mime_html_feed(&h, (const uint8_t *)"<script>x", 9, sink, &s);
    mime_html_end(&h, sink, &s);
    mime_html_feed(&h, (const uint8_t *)"<p>y", 4, sink, &s);
    mime_html_end(&h, sink, &s);
    CHECK(!strcmp(s.buf, "y"));
}

TEST_MAIN(RUN(text); RUN(blocks); RUN(pre); RUN(dropped); RUN(links); RUN(entities);
          RUN(entity_table); RUN(broken); RUN(newsletter); RUN(reuse);)
