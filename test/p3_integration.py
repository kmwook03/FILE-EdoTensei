#!/usr/bin/env python3
"""Integration tests for P3: Office (DOCX/XLSX/PPTX) and HWPX classification
across contiguous raw, two-fragment raw reassembly (forward & reverse), and NTFS."""
import collections
import hashlib
import io
import json
import pathlib
import random
import subprocess
import sys
import tempfile
import zipfile
from lxml import etree

from generate_fixtures import (
    make_jpeg,
    make_png,
    mft_record,
    nonresident_attribute,
    ntfs_image,
    resident_attribute,
)


def make_compressible_text(rng, count):
    words = ["forensic", "recovery", "package", "document", "section", "sheet", "slide", "archive"]
    return " ".join(rng.choice(words) + str(i) for i in range(count))


def make_docx(rng, body_words=15000):
    buf = io.BytesIO()
    text = make_compressible_text(rng, body_words)
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("[Content_Types].xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
            '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
            '<Default Extension="xml" ContentType="application/xml"/>'
            '<Override PartName="/word/document.xml" '
            'ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/>'
            '</Types>'
        ))
        zf.writestr("_rels/.rels", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
            '<Relationship Id="rId1" '
            'Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" '
            'Target="word/document.xml"/>'
            '</Relationships>'
        ))
        zf.writestr("word/document.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">'
            f'<w:body><w:p><w:r><w:t>{text}</w:t></w:r></w:p></w:body></w:document>'
        ))
    return buf.getvalue()


def make_xlsx(rng, row_count=4000):
    buf = io.BytesIO()
    rows = "".join(
        f'<row r="{i}"><c r="A{i}" t="inlineStr"><is><t>cell-{i}-{rng.randrange(100000)}</t></is></c></row>'
        for i in range(1, row_count + 1)
    )
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("[Content_Types].xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
            '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
            '<Default Extension="xml" ContentType="application/xml"/>'
            '<Override PartName="/xl/workbook.xml" '
            'ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/>'
            '<Override PartName="/xl/worksheets/sheet1.xml" '
            'ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/>'
            '</Types>'
        ))
        zf.writestr("_rels/.rels", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
            '<Relationship Id="rId1" '
            'Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" '
            'Target="xl/workbook.xml"/>'
            '</Relationships>'
        ))
        zf.writestr("xl/_rels/workbook.xml.rels", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
            '<Relationship Id="rId1" '
            'Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" '
            'Target="worksheets/sheet1.xml"/>'
            '</Relationships>'
        ))
        zf.writestr("xl/workbook.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" '
            'xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">'
            '<sheets><sheet name="Sheet1" sheetId="1" r:id="rId1"/></sheets></workbook>'
        ))
        zf.writestr("xl/worksheets/sheet1.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">'
            f'<sheetData>{rows}</sheetData></worksheet>'
        ))
    return buf.getvalue()


def make_pptx(rng, body_words=15000):
    buf = io.BytesIO()
    text = make_compressible_text(rng, body_words)
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("[Content_Types].xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
            '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
            '<Default Extension="xml" ContentType="application/xml"/>'
            '<Override PartName="/ppt/presentation.xml" '
            'ContentType="application/vnd.openxmlformats-officedocument.presentationml.presentation.main+xml"/>'
            '<Override PartName="/ppt/slides/slide1.xml" '
            'ContentType="application/vnd.openxmlformats-officedocument.presentationml.slide+xml"/>'
            '</Types>'
        ))
        zf.writestr("_rels/.rels", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
            '<Relationship Id="rId1" '
            'Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" '
            'Target="ppt/presentation.xml"/>'
            '</Relationships>'
        ))
        zf.writestr("ppt/_rels/presentation.xml.rels", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
            '<Relationship Id="rId1" '
            'Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide" '
            'Target="slides/slide1.xml"/>'
            '</Relationships>'
        ))
        zf.writestr("ppt/presentation.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<p:presentation xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main" '
            'xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">'
            '<p:sldIdLst><p:sldId id="256" r:id="rId1"/></p:sldIdLst></p:presentation>'
        ))
        zf.writestr("ppt/slides/slide1.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<p:sld xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main" '
            'xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main">'
            f'<p:cSld><p:spTree><p:sp><p:txBody><a:p><a:r><a:t>{text}</a:t></a:r></a:p></p:txBody></p:sp></p:spTree></p:cSld>'
            '</p:sld>'
        ))
    return buf.getvalue()


def make_hwpx(rng, body_words=15000):
    buf = io.BytesIO()
    text = make_compressible_text(rng, body_words)
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("mimetype", "application/hwp+zip", compress_type=zipfile.ZIP_STORED)
        zf.writestr("version.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<hv:HCFVersion xmlns:hv="http://www.hancom.co.kr/hwpml/2011/version" '
            'tagetApplication="WORDPROCESSOR" major="5" minor="1" micro="0" buildNumber="1"/>'
        ))
        zf.writestr("META-INF/container.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<ocf:container xmlns:ocf="urn:oasis:names:tc:opendocument:xmlns:container">'
            '<ocf:rootfiles>'
            '<ocf:rootfile full-path="Contents/content.hpf" media-type="application/hwpml-package+xml"/>'
            '</ocf:rootfiles></ocf:container>'
        ))
        zf.writestr("Contents/content.hpf", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<opf:package xmlns:opf="http://www.idpf.org/2007/opf/" version="" unique-identifier="">'
            '<opf:manifest>'
            '<opf:item id="header" href="Contents/header.xml" media-type="application/xml"/>'
            '<opf:item id="section0" href="Contents/section0.xml" media-type="application/xml"/>'
            '</opf:manifest>'
            '<opf:spine>'
            '<opf:itemref idref="header" linear="yes"/>'
            '<opf:itemref idref="section0" linear="yes"/>'
            '</opf:spine>'
            '</opf:package>'
        ))
        zf.writestr("Contents/header.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<hh:head xmlns:hh="http://www.hancom.co.kr/hwpml/2011/head" version="1.4" secCnt="1"/>'
        ))
        zf.writestr("Contents/section0.xml", (
            '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
            '<hs:sec xmlns:hs="http://www.hancom.co.kr/hwpml/2011/section" '
            'xmlns:hp="http://www.hancom.co.kr/hwpml/2011/paragraph">'
            f'<hp:p><hp:run><hp:t>{text}</hp:t></hp:run></hp:p></hs:sec>'
        ))
    return buf.getvalue()


def make_plain_zip(rng, size=60000):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("notes.txt", make_compressible_text(rng, size // 8))
    return buf.getvalue()


def verify_recovered_package(path, expected_format):
    """Independently open and parse every XML part in recovered Office/HWPX packages."""
    assert path.suffix == f".{expected_format}", (path, expected_format)
    with zipfile.ZipFile(path, "r") as zf:
        assert zf.testzip() is None, f"CRC check failed for {path}"
        if expected_format in ("docx", "xlsx", "pptx"):
            ct = etree.fromstring(zf.read("[Content_Types].xml"))
            rels = etree.fromstring(zf.read("_rels/.rels"))
            assert ct.tag.endswith("Types") and rels.tag.endswith("Relationships")
            expected_part = {"docx": "word/document.xml", "xlsx": "xl/workbook.xml", "pptx": "ppt/presentation.xml"}[expected_format]
            main_root = etree.fromstring(zf.read(expected_part))
            expected_tag = {"docx": "document", "xlsx": "workbook", "pptx": "presentation"}[expected_format]
            assert main_root.tag.endswith(expected_tag)
        elif expected_format == "hwpx":
            assert zf.read("mimetype") == b"application/hwp+zip"
            assert etree.fromstring(zf.read("version.xml")).tag.endswith("HCFVersion")
            assert etree.fromstring(zf.read("META-INF/container.xml")).tag.endswith("container")
            assert etree.fromstring(zf.read("Contents/content.hpf")).tag.endswith("package")
            assert etree.fromstring(zf.read("Contents/header.xml")).tag.endswith("head")
            assert etree.fromstring(zf.read("Contents/section0.xml")).tag.endswith("sec")


def sha256_path(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def main():
    program = str(pathlib.Path(sys.argv[1]).resolve())
    rng = random.Random(20260303)

    with tempfile.TemporaryDirectory(prefix="fileedo-p3-") as temporary:
        root = pathlib.Path(temporary)

        def carve(name, image, expected_items, *, mode="raw", expect_method=None):
            """expected_items: list of (format_id, bytes)"""
            source = root / f"{name}.img"
            source.write_bytes(image)
            output = root / f"{name}-out"
            report = root / f"{name}.jsonl"
            proc = subprocess.run([program, "--mode", mode, "--output", str(output),
                                   "--report", str(report), str(source)],
                                  capture_output=True, text=True)
            assert proc.returncode == 0, (name, proc.returncode, proc.stdout, proc.stderr)
            records = [json.loads(line) for line in report.read_text().splitlines()]
            summary = records[-1]
            assert summary["complete"] and summary["errors"] == 0, (name, summary)
            accepted = [r for r in records[:-1] if r["accepted"]]
            assert len(accepted) == summary["accepted"] == len(expected_items), (name, len(accepted), len(expected_items))
            got_pairs = []
            for r in accepted:
                p = pathlib.Path(r["output_path"])
                assert p.exists(), (name, p)
                if r["format"] in ("zip", "docx", "xlsx", "pptx", "hwpx"):
                    verify_recovered_package(p, r["format"])
                got_pairs.append((r["format"], sha256_path(p)))
                if expect_method is not None and r["format"] in ("zip", "docx", "xlsx", "pptx", "hwpx"):
                    assert r["method"] == expect_method, (name, r["format"], r["method"], expect_method)
            want_pairs = [(fmt, hashlib.sha256(data).hexdigest()) for fmt, data in expected_items]
            assert collections.Counter(got_pairs) == collections.Counter(want_pairs), (name, got_pairs, want_pairs)
            return records

        plain_zip = make_plain_zip(rng)
        docx = make_docx(rng)
        xlsx = make_xlsx(rng)
        pptx = make_pptx(rng)
        hwpx = make_hwpx(rng)
        jpeg = make_jpeg(512)
        png = make_png()
        pdf = b"%PDF-1.4\n1 0 obj\n<<>>\nendobj\nxref\nstartxref\n0\n%%EOF\n"

        # 1. Contiguous raw image with all 5 ZIP-family formats + legacy JPG/PNG/PDF.
        mixed = b"\x00" * 4096
        for blob in (plain_zip, docx, xlsx, pptx, hwpx, jpeg, png, pdf):
            mixed += blob + b"\x00" * 4096
        carve("contiguous-all-formats", mixed, [
            ("zip", plain_zip), ("docx", docx), ("xlsx", xlsx), ("pptx", pptx), ("hwpx", hwpx),
            ("jpeg", jpeg), ("png", png), ("pdf", pdf),
        ])

        # 2. Two-fragment forward AND reverse raw reassembly for all 5 ZIP-family formats!
        gap = rng.randbytes(8192)
        for fmt, blob in (("zip", plain_zip), ("docx", docx), ("xlsx", xlsx), ("pptx", pptx), ("hwpx", hwpx)):
            assert len(blob) > 16384, (fmt, len(blob))
            split = ((len(blob) // 2) // 512) * 512
            fwd_img = b"\x00" * 4096 + blob[:split] + b"\x00" * 512 + jpeg + gap + blob[split:] + b"\x00" * 4096
            carve(f"frag-fwd-{fmt}", fwd_img, [(fmt, blob), ("jpeg", jpeg)], expect_method="raw_reassembled")

            rev_img = b"\x00" * 4096 + blob[split:] + gap + blob[:split] + b"\x00" * 4096
            carve(f"frag-rev-{fmt}", rev_img, [(fmt, blob)], expect_method="raw_reassembled")

        # 3. NTFS metadata recovery (resident + fragmented nonresident extents) for Office & HWPX.
        small_docx = make_docx(rng, body_words=1)
        assert len(small_docx) < 940, len(small_docx)
        ntfs_res = ntfs_image()
        ntfs_res[1536:2560] = mft_record([resident_attribute(small_docx)])
        carve("ntfs-resident-docx", ntfs_res, [("docx", small_docx)], mode="hybrid", expect_method="ntfs_metadata")

        for fmt, blob in (("docx", make_docx(rng, body_words=300)),
                          ("xlsx", make_xlsx(rng, row_count=80)),
                          ("pptx", make_pptx(rng, body_words=300)),
                          ("hwpx", make_hwpx(rng, body_words=300))):
            clusters_tail = (len(blob) - 512 + 511) // 512
            ntfs = ntfs_image(size=max(32768, 8192 + (clusters_tail + 4) * 512))
            ntfs[4096:4608] = blob[:512]
            ntfs[8192:8192 + len(blob) - 512] = blob[512:]
            ntfs[1536:2560] = mft_record([nonresident_attribute(len(blob), [(8, 1), (16, clusters_tail)])])
            carve(f"ntfs-nonresident-{fmt}", ntfs, [(fmt, blob)], mode="ntfs", expect_method="ntfs_metadata")

        # 4. Ambiguous / spoofed / unsupported-subtype packages stay .zip; corrupt packages rejected.
        spoof = io.BytesIO()
        with zipfile.ZipFile(spoof, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("word/document.xml", "<w:document/>")
            zf.writestr("Contents/section0.xml", "<hs:sec/>")
        carve("spoof-stays-zip", b"\x00" * 4096 + spoof.getvalue() + b"\x00" * 4096, [("zip", spoof.getvalue())])

        corrupt_docx = bytearray(docx)
        corrupt_docx[len(corrupt_docx) // 2] ^= 0x80
        carve("corrupt-docx-rejected", b"\x00" * 4096 + bytes(corrupt_docx) + b"\x00" * 4096, [])

        split = ((len(docx) // 2) // 512) * 512
        corrupt_frag = bytearray(docx)
        corrupt_frag[split + 1024] ^= 0x80
        carve("corrupt-frag-docx-rejected",
              b"\x00" * 4096 + bytes(corrupt_frag[:split]) + gap + bytes(corrupt_frag[split:]) + b"\x00" * 4096, [])

    print("All P3 Office/HWPX classification integration tests passed")


if __name__ == "__main__":
    main()
