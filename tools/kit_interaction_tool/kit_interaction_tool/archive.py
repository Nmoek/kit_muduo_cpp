"""Bounded single-frame zstd decoding and strict stdlib ustar reading.

No tar encoding/decoding is implemented here. TarInfo's extension hook rejects
unsupported types before tarfile consumes a PAX/GNU/sparse extension body.
"""
from contextlib import contextmanager
import hashlib
import html
import io
import json
import os
from pathlib import Path
import re
import shutil
import tarfile
import tempfile
import zstandard as zstd

MAX_OUTPUT = 4 * 1024**3
MAX_RAW = 64 * 1024**2
MAX_MANIFEST = 128 * 1024**2
MAX_JSONL = 2 * 1024**3
MAX_LINE = 256 * 1024
MAX_MEMBERS = 100002
MAX_RECORDS = 50000
MAX_WINDOW = 256 * 1024**2
UUID = r"[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}"
UUID_RE = re.compile(UUID)
RAW_RE = re.compile(rf"raw/({UUID})/(request|response)\.bin")
SHA_RE = re.compile(r"[0-9a-f]{64}")


def ensure(condition, message):
    if not condition:
        raise ValueError(message)


def integer(value, minimum=0, maximum=MAX_OUTPUT):
    ensure(type(value) is int and minimum <= value <= maximum, "invalid integer or size")
    return value


def uuid(value):
    ensure(isinstance(value, str) and UUID_RE.fullmatch(value), "invalid UUIDv7")
    return value


def strict_json(data):
    def pairs(values):
        result = {}
        for key, value in values:
            ensure(key not in result, "duplicate JSON key")
            result[key] = value
        return result
    return json.loads(data, object_pairs_hook=pairs,
                      parse_constant=lambda value: (_ for _ in ()).throw(ValueError("non-finite JSON number")))


class BoundedDecoder(io.RawIOBase):
    """Small compressed feeds bound each native allocation; reads stay <=64 KiB.

    A zstd block produces at most 128 KiB. Feeding 64 compressed bytes bounds
    even very small RLE blocks; an additional 8 MiB allocation guard is enforced.
    python-zstandard 0.25.0 cext/cffi pass max_window_size directly to native
    ZSTD_DCtx_setMaxWindowSize in bytes (despite the bundled docstring saying KiB).
    Runtime boundary tests cover this pinned behavior.
    """
    def __init__(self, source):
        prefix = source.read(18)
        params = zstd.get_frame_parameters(prefix)
        ensure(params.window_size <= MAX_WINDOW, "zstd window exceeds 256 MiB")
        self.source = source
        self.decoder = zstd.ZstdDecompressor(max_window_size=MAX_WINDOW).decompressobj()
        self.pending_input = prefix
        self.pending = bytearray()
        self.output_bytes = 0
        self.delivered = 0
        self.history = bytearray()
        self.frame_done = False

    def readable(self):
        return True

    def read(self, size=-1):
        ensure(0 <= size <= 65536, "unbounded decompression read forbidden")
        if size == 0:
            return b""
        while not self.pending and not self.frame_done:
            compressed = self.pending_input or self.source.read(64)
            self.pending_input = b""
            ensure(compressed, "truncated zstd frame")
            decoded = self.decoder.decompress(compressed)
            ensure(len(decoded) <= 8 * 1024**2, "zstd output block exceeds allocation budget")
            self.output_bytes += len(decoded)
            ensure(self.output_bytes <= MAX_OUTPUT, "decompressed output exceeds 4 GiB")
            self.pending.extend(decoded)
            if self.decoder.eof:
                ensure(not self.decoder.unused_data and not self.source.read(1), "second frame or trailing compressed bytes")
                self.frame_done = True
        count = min(size, len(self.pending))
        result = bytes(self.pending[:count])
        del self.pending[:count]
        self.delivered += count
        self.history.extend(result)
        if len(self.history) > 65536:
            del self.history[:-65536]
        return result

    def close(self):
        self.pending.clear()
        self.pending_input = b""
        self.decoder = None
        super().close()

    def finish_tar(self, members_end):
        history_start = self.delivered - len(self.history)
        ensure(history_start <= members_end <= self.delivered, "tar read-ahead exceeds validation budget")
        ensure(not any(self.history[members_end-history_start:]), "nonzero data after tar members")
        while True:
            block = self.read(65536)
            if not block:
                break
            ensure(not any(block), "nonzero data after tar terminator")
        ensure(self.frame_done and self.delivered >= members_end + 1024,
               "tar terminator or zstd checksum missing")
        ensure(self.delivered % 512 == 0, "tar padding is not block aligned")


def check_member(member):
    ensure(member.type in (tarfile.REGTYPE, tarfile.AREGTYPE), "only ordinary ustar files are supported")
    if member.name == "manifest.json":
        maximum = MAX_MANIFEST
    elif member.name == "records.jsonl":
        maximum = MAX_JSONL
    else:
        ensure(RAW_RE.fullmatch(member.name), "unexpected member path")
        maximum = MAX_RAW
    integer(member.size, maximum=maximum)
    ensure(not member.linkname and not member.sparse, "links and sparse entries forbidden")


class StrictUstarInfo(tarfile.TarInfo):
    @classmethod
    def frombuf(cls, buffer, encoding, errors):
        # Validate exact POSIX ustar signature before the stdlib processes members.
        if buffer and any(buffer):
            ensure(buffer[257:265] == b"ustar\x0000", "only POSIX ustar is supported")
        return super().frombuf(buffer, encoding, errors)

    def _proc_member(self, archive):
        check_member(self)
        return super()._proc_member(archive)


@contextmanager
def open_archive(path):
    with open(path, "rb") as source:
        with BoundedDecoder(source) as decoded:
            with tarfile.open(fileobj=decoded, mode="r|", tarinfo=StrictUstarInfo,
                              encoding="utf-8", errors="strict") as archive:
                yield archive, decoded


def manifest_members(manifest):
    ensure(isinstance(manifest, dict) and manifest.get("format_version") == 1,
           "unsupported manifest format version")
    ensure(manifest.get("archive_format") == "tar+zstd", "unsupported archive format")
    session = manifest.get("session", {})
    uuid(session.get("session_id"))
    integer(session.get("evicted_records"))
    integer(session.get("evicted_bytes"), maximum=2**63-1)
    ensure(session.get("state") in ("paused", "sealed"), "unstable exported session")
    ensure(isinstance(manifest.get("gaps"), list), "manifest gaps missing")
    for gap in manifest["gaps"]:
        ensure(gap.get("reason") in ("manual_pause", "queue_full", "persist_failed", "capacity_auto_pause", "shutdown_drop"), "unknown gap reason")
        integer(gap.get("from_ms"), maximum=2**63-1)
        if gap.get("to_ms") is not None:
            integer(gap["to_ms"], gap["from_ms"], 2**63-1)
        integer(gap.get("dropped_records"), maximum=2**63-1)
        integer(gap.get("dropped_bytes"), maximum=2**63-1)
    selection = manifest.get("selection", {})
    integer(selection.get("record_count"), maximum=MAX_RECORDS)
    integer(selection.get("logical_size_bytes"), maximum=MAX_JSONL)
    ensure(selection.get("mode") in ("filter", "record_ids"), "unknown export selection")
    ensure(isinstance(manifest.get("members"), list) and len(manifest["members"]) < MAX_MEMBERS, "invalid member manifest")
    members = {}
    for item in manifest["members"]:
        path = item.get("path")
        ensure(path == "records.jsonl" or (isinstance(path, str) and RAW_RE.fullmatch(path)), "unsafe manifest path")
        ensure(path not in members, "duplicate manifest member")
        integer(item.get("size_bytes"), maximum=MAX_JSONL if path == "records.jsonl" else MAX_RAW)
        ensure(isinstance(item.get("sha256"), str) and SHA_RE.fullmatch(item["sha256"]), "invalid manifest digest")
        members[path] = item
    ensure("records.jsonl" in members, "records.jsonl missing from manifest")
    return members


def ranges(ref, side_size):
    integer(ref.get("size_bytes"), maximum=MAX_RAW)
    ensure(isinstance(ref.get("ranges"), list), "payload ranges missing")
    previous = total = 0
    for part in ref["ranges"]:
        offset = integer(part.get("offset"), maximum=side_size)
        length = integer(part.get("length"), 1, side_size)
        ensure(offset >= previous and length <= side_size-offset, "overlapping or out-of-bounds payload ranges")
        previous = offset + length
        total += length
    ensure(total == ref["size_bytes"], "payload ranges total differs from declared size")


def check_record(record, manifest, members, ids, refs):
    rid = uuid(record.get("record_id"))
    ensure(rid not in ids, "duplicate record UUID")
    ensure(record.get("session_id") == manifest["session"]["session_id"], "record belongs to different session")
    ensure(record.get("project_id") == manifest["session"].get("project_id"), "record project mismatch")
    ensure(record.get("scope") in ("project", "protocol"), "invalid record scope")
    ensure(record.get("protocol_type") in ("http", "https", "custom_tcp"), "invalid protocol type")
    expected_paths = set()
    side_lengths = {}
    for side in ("request", "response"):
        value = record.get(side, {})
        length = integer(value.get("length"), maximum=MAX_RAW)
        side_lengths[side] = length
        path = f"raw/{rid}/{side}.bin"
        if length:
            ensure(value.get("path") == path and path in members, "record side member missing or mismatched")
            ensure(members[path]["size_bytes"] == length, "record side length mismatch")
            expected_paths.add(path)
        else:
            ensure(value.get("path") is None and path not in members, "empty side must not create a member")
    ensure(isinstance(record.get("payload_refs"), list), "payload refs missing")
    part_indices = set()
    for ref in record["payload_refs"]:
        refid = uuid(ref.get("payload_ref_id"))
        ensure(refid not in refs, "duplicate payload UUID")
        refs.add(refid)
        side = ref.get("side")
        ensure(side in ("request", "response"), "invalid payload side")
        ensure(ref.get("ref_kind") in ("whole_body", "multipart_part"), "unknown payload kind")
        if ref["ref_kind"] == "multipart_part":
            index = integer(ref.get("part_index"), maximum=1023)
            ensure((side, index) not in part_indices, "duplicate multipart index")
            part_indices.add((side, index))
        else:
            ensure(ref.get("part_index") is None, "whole body cannot have a part index")
        ranges(ref, side_lengths[side])
        source = ref.get("source_meta")
        if source is not None:
            ensure(isinstance(source, dict) and set(source) <= {"media_type", "charset", "field_name", "filename"}, "invalid source metadata")
            for key, limit in (("media_type",128),("charset",64),("field_name",256),("filename",256)):
                ensure(isinstance(source.get(key,""),str) and len(source.get(key,"").encode("utf-8"))<=limit, "source metadata too long")
    return rid, expected_paths, sum(side_lengths.values())


def exclusive_file(path):
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
    return os.fdopen(os.open(path, flags, 0o600), "wb")


def read_blocks(source, digest, sink=None):
    size = 0
    while True:
        block = source.read(65536)
        if not block:
            break
        size += len(block)
        digest.update(block)
        if sink:
            sink.write(block)
    return size


def image_type(prefix):
    if prefix.startswith(b"\x89PNG\r\n\x1a\n"):
        return "png"
    if prefix.startswith(b"\xff\xd8\xff"):
        return "jpeg"
    if prefix.startswith((b"GIF87a", b"GIF89a")):
        return "gif"
    if prefix.startswith(b"RIFF") and prefix[8:12] == b"WEBP":
        return "webp"
    return None


def extract_payloads(side_file, record, side, directory, previews):
    for ref in record["payload_refs"]:
        if ref["side"] != side:
            continue
        index = f"part-{ref['part_index']}" if ref["ref_kind"] == "multipart_part" else "body"
        name = f"{record['record_id']}-{side}-{index}-{ref['payload_ref_id']}.bin"
        prefix = bytearray()
        with exclusive_file(directory / name) as output:
            for part in ref["ranges"]:
                side_file.seek(part["offset"])
                remaining = part["length"]
                while remaining:
                    block = side_file.read(min(65536, remaining))
                    ensure(block, "payload extraction ended early")
                    output.write(block)
                    if len(prefix) < 65536:
                        prefix.extend(block[:65536-len(prefix)])
                    remaining -= len(block)
        source = ref.get("source_meta") or {}
        title = source.get("field_name") or index
        # source MIME is a hint; only detected raster bytes may become an <img>.
        raster = image_type(prefix)
        if raster and ref["size_bytes"] <= 16 * 1024**2:
            content = f'<img alt="{html.escape(title, quote=True)}" src="{name}">'
        else:
            media = source.get("media_type", "")
            if media.startswith("text/") or media.endswith(("json", "xml")):
                text = bytes(prefix).decode("utf-8", "replace")
            else:
                text = bytes(prefix[:256]).hex(" ")
            content = "<pre>" + html.escape(text) + "</pre>"
        previews.write(f'<section><h3>{html.escape(title)}</h3><a download href="{name}">下载 {html.escape(name)}</a>{content}</section>\n')


def process(path, output=None, preview=False):
    """Validate the entire archive before publishing any extraction result.

    The output directory must be new. A single rename publishes validated content
    inside it; a failure removes only this invocation's staging/empty directory.
    """
    destination = Path(output).absolute() if output is not None else None
    if destination:
        ensure(not destination.exists(), "output directory already exists")
        ensure(destination.parent.is_dir(), "output parent directory must exist")
    staging = Path(tempfile.mkdtemp(prefix=".kit-history-", dir=destination.parent if destination else None))
    created_output = False
    try:
        with tempfile.TemporaryFile("w+b") as jsonl, tempfile.TemporaryFile("w+", encoding="utf-8") as previews:
            with open_archive(path) as (archive, decoded):
                seen = set()
                records = {}
                refids = set()
                referenced = set()
                logical = 0
                end = 0
                manifest = None
                members = {}
                for index, member in enumerate(archive):
                    ensure(index < MAX_MEMBERS, "too many archive members")
                    check_member(member)
                    ensure(member.name not in seen, "duplicate tar member")
                    if index == 0:
                        ensure(member.name == "manifest.json", "manifest must be first")
                    elif index == 1:
                        ensure(member.name == "records.jsonl", "records.jsonl must be second")
                    else:
                        ensure(RAW_RE.fullmatch(member.name), "unexpected tar member order")
                    seen.add(member.name)
                    end = member.offset_data + ((member.size+511)//512)*512
                    digest = hashlib.sha256()
                    with archive.extractfile(member) as source:
                        if index == 0:
                            manifest = strict_json(source.read(MAX_MANIFEST+1))
                            members = manifest_members(manifest)
                            continue
                        ensure(member.name in members and member.size == members[member.name]["size_bytes"], "tar member differs from manifest")
                        if index == 1:
                            count = 0
                            while True:
                                line = source.readline(MAX_LINE+1)
                                if not line:
                                    break
                                ensure(len(line)<=MAX_LINE and line.endswith(b"\n"), "JSONL line exceeds limit or lacks newline")
                                count += len(line)
                                digest.update(line)
                                record = strict_json(line)
                                rid, paths, size = check_record(record, manifest, members, records, refids)
                                ensure(len(records)<MAX_RECORDS, "too many records")
                                records[rid] = jsonl.tell()
                                jsonl.write(line)
                                referenced.update(paths)
                                logical += size
                            ensure(count == member.size, "JSONL member ended early")
                        else:
                            match = RAW_RE.fullmatch(member.name)
                            rid, side = match.groups()
                            ensure(rid in records and member.name in referenced, "raw member has no matching record")
                            with tempfile.TemporaryFile("w+b") as side_file:
                                count = read_blocks(source, digest, side_file if destination else None)
                                ensure(count == member.size, "raw member ended early")
                                if destination:
                                    jsonl.seek(records[rid]); record = strict_json(jsonl.readline(MAX_LINE+1))
                                    side_file.seek(0)
                                    with exclusive_file(staging / f"{rid}-{side}.bin") as raw:
                                        shutil.copyfileobj(side_file, raw, 65536)
                                    extract_payloads(side_file, record, side, staging, previews)
                        ensure(digest.hexdigest() == members[member.name]["sha256"], "member SHA-256 mismatch")
                ensure(manifest is not None and seen == {"manifest.json"} | set(members), "missing or extra archive members")
                ensure(referenced == set(members)-{"records.jsonl"}, "manifest raw members do not match JSONL sides")
                ensure(len(records)==manifest["selection"]["record_count"] and logical==manifest["selection"]["logical_size_bytes"], "selection count or logical size mismatch")
                decoded.finish_tar(end)
            if destination:
                with exclusive_file(staging / "manifest.json") as target:
                    target.write(json.dumps(manifest, ensure_ascii=False, indent=2).encode("utf-8"))
                if preview:
                    with exclusive_file(staging / "index.html") as target:
                        def emit(text):
                            target.write(text.encode("utf-8"))
                        emit('<!doctype html><meta charset="utf-8"><meta http-equiv="Content-Security-Policy" content="default-src \'none\'; img-src \'self\' data:; style-src \'unsafe-inline\';"><title>Kit 历史预览</title><h1>协议交互历史</h1>')
                        emit(f'<p>已覆盖 {manifest["session"]["evicted_records"]} 条；本包含 {len(manifest["gaps"])} 个不连续区间。</p>')
                        emit('<pre>'+html.escape(json.dumps(manifest["gaps"],ensure_ascii=False,indent=2))+'</pre>')
                        previews.seek(0)
                        while True:
                            text = previews.read(65536)
                            if not text:
                                break
                            emit(text)
                destination.mkdir(mode=0o700)
                created_output = True
                os.rename(staging, destination / "content")
            return manifest
    except Exception:
        if created_output:
            # The exclusively-created output can only contain this invocation's files.
            shutil.rmtree(destination)
        raise
    finally:
        if staging.exists():
            shutil.rmtree(staging)
