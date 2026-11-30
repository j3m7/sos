#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# MIME fixture messages for tests/test_mime_parse.c (docs/design/email-mime.md §9): the shapes
# real mail comes in, made with python3's email package (not real mail; every address is
# example.com). Boundaries, dates and message IDs are fixed, so a re-run writes the same bytes.
#
#   python3 -I tools/make-mime-fixtures.py tests/data/mime
#
# test_mime_parse.c checks each file's part list (IMAP numbers and types); a change here that
# changes a shape needs the list there changed too.

import os
import sys
from email import policy
from email.message import EmailMessage
from email.mime.application import MIMEApplication
from email.mime.image import MIMEImage
from email.mime.message import MIMEMessage
from email.mime.multipart import MIMEMultipart
from email.mime.text import MIMEText

OUT = sys.argv[1]
CRLF = policy.SMTP              # what an IMAP server sends
LF = policy.default

PDF = b"%PDF-1.4\n" + bytes(range(256)) * 4 + b"\n%%EOF\n"
PNG = b"\x89PNG\r\n\x1a\n" + bytes(range(200))


def head(m, subject):
    m["From"] = "Ann Example <ann@example.com>"
    m["To"] = "bob@example.com"
    m["Subject"] = subject
    m["Date"] = "Sun, 29 Nov 2026 12:00:00 +0000"
    m["Message-ID"] = "<" + subject.encode("ascii", "replace").hex()[:16] + "@example.com>"
    return m


def write(name, m, pol=CRLF):
    data = m.as_bytes(policy=pol) if not isinstance(m, bytes) else m
    with open(os.path.join(OUT, name), "wb") as f:
        f.write(data)


def text(body, sub="plain"):
    return MIMEText(body, sub, "utf-8")


def multi(sub, parts, boundary):
    m = MIMEMultipart(sub, boundary=boundary)
    for p in parts:
        m.attach(p)
    return m


def attachment(data, maintype, subtype, filename):
    if maintype == "image":
        a = MIMEImage(data, subtype)
    else:
        a = MIMEApplication(data, subtype)
    a.add_header("Content-Disposition", "attachment", filename=filename)
    return a


def main():
    os.makedirs(OUT, exist_ok=True)

    # 1. Plain US-ASCII, LF line ends (as a file copied from a PC might be).
    m = head(EmailMessage(), "plain")
    m.set_content("Hello.\nA plain message.\n", cte="7bit")
    write("plain.eml", m, LF)

    # 2. Quoted-printable UTF-8, with a soft break.
    m = head(EmailMessage(), "qp")
    m.set_content("Café crème, " + "long line " * 10 + "€\n",
                  cte="quoted-printable")
    write("qp.eml", m)

    # 3. Base64 UTF-8.
    m = head(EmailMessage(), "base64")
    m.set_content("¡Hola! 世界\n", cte="base64")
    write("base64.eml", m)

    # 4. multipart/alternative: plain and HTML.
    m = head(multi("alternative", [text("Plain body.\n"),
                                   text("<p>HTML <b>body</b>.</p>\n", "html")],
                   "alt-boundary-1"), "alternative")
    write("alternative.eml", m)

    # 5. multipart/mixed with two attachments.
    m = head(multi("mixed", [text("See attached.\n"),
                             attachment(PDF, "application", "pdf", "report.pdf"),
                             attachment(PNG, "image", "png", "photo.png")],
                   "mixed-boundary-1"), "mixed")
    write("mixed.eml", m)

    # 6. Nested: mixed { alternative { plain, related { html, image } }, attachment }.
    related = multi("related", [text("<p>Hi <img src=\"cid:logo\"></p>\n", "html"),
                                attachment(PNG, "image", "png", "logo.png")], "rel-b")
    alt = multi("alternative", [text("Hi.\n"), related], "alt-b")
    m = head(multi("mixed", [alt, attachment(PDF, "application", "pdf", "a.pdf")], "mix-b"),
             "nested")
    write("nested.eml", m)

    # 7. HTML only.
    m = head(EmailMessage(), "html only")
    m.set_content("<html><body><p>Only HTML.</p></body></html>\n", subtype="html")
    write("html-only.eml", m)

    # 8. RFC 2231 filenames (non-ASCII, long enough to be continued) and an RFC 2047 subject.
    long_name = "résumé " + "très long nom de fichier " * 4 + ".pdf"
    m = head(multi("mixed", [text("Names.\n"),
                             attachment(PDF, "application", "pdf", "€ uro.pdf"),
                             attachment(PDF, "application", "pdf", long_name)], "b2231"),
             "café €")
    write("rfc2231.eml", m)

    # 9. A missing closing boundary: the last part runs to the end of the file.
    m = head(multi("mixed", [text("First.\n"), text("Second, cut short.\n")], "cut-b"),
             "missing boundary")
    data = m.as_bytes(policy=CRLF).replace(b"--cut-b--", b"")
    write("missing-boundary.eml", data)

    # 10. A forwarded message (message/rfc822) that is itself multipart.
    inner = head(multi("alternative", [text("Inner plain.\n"), text("<p>Inner</p>\n", "html")],
                       "inner-b"), "inner")
    fwd = MIMEMessage(inner)
    fwd.add_header("Content-Disposition", "attachment", filename="forwarded.eml")
    m = head(multi("mixed", [text("Forwarding.\n"), fwd], "outer-b"), "rfc822")
    write("rfc822.eml", m)

    # 11. A forwarded message that is one text part.
    inner = head(EmailMessage(), "inner single")
    inner.set_content("Just text.\n")
    m = head(multi("mixed", [text("Fwd:\n"), MIMEMessage(inner)], "fwd-b"), "rfc822 single")
    write("rfc822-single.eml", m)

    # 12. Ten nested multiparts: the walker opens eight levels and lists the rest as one part.
    part = text("Deepest.\n")
    for level in range(10, 0, -1):
        part = multi("mixed", [part], "deep-%d" % level)
    write("deep.eml", head(part, "deep"))

    # 13. No MIME-Version, no Content-Type, 8-bit Windows-1252 text: one text/plain part.
    write("not-mime.eml",
          b"From: ann@example.com\r\nSubject: old\r\n\r\nCaf\xe9 \x93quoted\x94\r\n")


if __name__ == "__main__":
    main()
