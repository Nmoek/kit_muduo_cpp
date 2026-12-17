"""Format, resource-bound, and output-safety regression tests using stdlib ustar."""
import hashlib
import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zstandard as zstd
from kit_interaction_tool import archive as tool

RID = "018f4f20-1f1d-7b65-9d11-7b6d5f5e0a01"
SID = "018f4f20-1f1d-7b65-9d11-7b6d5f5e0a02"
REF = "018f4f20-1f1d-7b65-9d11-7b6d5f5e0a03"


def sample(raw=b"ab--cd", filename="../../evil.svg", media="text/plain"):
    record = {"record_id": RID, "session_id": SID, "project_id": 12,
              "scope": "protocol", "protocol_type": "http", "result": "matched",
              "request": {"path": f"raw/{RID}/request.bin", "length": len(raw)},
              "response": {"path": None, "length": 0},
              "payload_refs": [{"payload_ref_id": REF, "side": "request", "ref_kind": "whole_body",
                                "part_index": None, "ranges": [{"offset": 0, "length": 2}, {"offset": 4, "length": 2}],
                                "size_bytes": 4, "source_meta": {"media_type": media, "charset": "utf-8",
                                "filename": filename, "field_name": "<unsafe>"}}]}
    return record, raw


def build(record=None, raw=None, mutate_manifest=None, extra=None, tar_format=tarfile.USTAR_FORMAT):
    if record is None:
        record, raw = sample()
    line = (json.dumps(record)+"\n").encode()
    members = [("records.jsonl", line), (f"raw/{RID}/request.bin", raw)]
    manifest = {"format_version": 1, "archive_format": "tar+zstd", "exported_at_ms": 100,
                "session": {"session_id": SID, "project_id": 12, "state": "sealed", "evicted_records": 5, "evicted_bytes": 20},
                "selection": {"mode": "record_ids", "record_count": 1, "logical_size_bytes": len(raw)},
                "gaps": [{"reason": "manual_pause", "from_ms": 10, "to_ms": 20, "dropped_records": 0, "dropped_bytes": 0}],
                "members": [{"path": name, "size_bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
                            for name, data in members]}
    if mutate_manifest:
        mutate_manifest(manifest)
    output = io.BytesIO()
    with tarfile.open(fileobj=output, mode="w", format=tar_format) as archive:
        for name, data in [("manifest.json",json.dumps(manifest).encode())]+members:
            info = tarfile.TarInfo(name); info.size = len(data); info.mode = 0o644
            archive.addfile(info, io.BytesIO(data))
        if extra:
            info, data = extra
            archive.addfile(info, io.BytesIO(data))
    return output.getvalue()


class ArchiveTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.path = self.root/"test.tar.zst"

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, tar, **options):
        self.path.write_bytes(zstd.ZstdCompressor(write_checksum=True, **options).compress(tar))

    # 思路：合法不连续 ranges 顺序串接；上传 filename 仅展示，不作为输出路径。
    # 示例：ab--cd→abcd，filename ../../evil.svg 无法逃出全新输出目录。
    def test_validate_extract_and_safe_preview(self):
        self.write(build())
        manifest = tool.process(self.path)
        self.assertEqual(manifest["session"]["evicted_records"], 5)
        output = self.root/"extracted"
        tool.process(self.path, output, preview=True)
        payloads = list((output/"content").glob("*-body-*.bin"))
        self.assertEqual(len(payloads),1)
        self.assertEqual(payloads[0].read_bytes(),b"abcd")
        preview=(output/"content"/"index.html").read_text()
        self.assertIn("&lt;unsafe&gt;", preview)
        self.assertNotIn("<unsafe>", preview)
        self.assertFalse((self.root/"evil.svg").exists())

    # 思路：不能把高压缩比当异常；以绝对解压输出/成员/window 为资源界。
    # 示例：16 MiB 全零 raw 通常仅数百字节压缩，仍必须完整校验成功。
    def test_high_ratio_zero_payload_is_valid(self):
        record, _ = sample()
        raw=bytes(16*1024**2)
        record["request"]["length"]=len(raw)
        record["payload_refs"][0]["ranges"]=[{"offset":0,"length":len(raw)}]
        record["payload_refs"][0]["size_bytes"]=len(raw)
        self.write(build(record,raw))
        self.assertLess(self.path.stat().st_size,2000)
        self.assertEqual(tool.process(self.path)["selection"]["logical_size_bytes"],len(raw))

    # 思路：tar 成功停止不代表 zstd checksum/帧尾完整；截断与双帧均必须拒绝。
    # 示例：去掉最后一字节、追加第二帧、追加垃圾，三种输入都失败。
    def test_truncated_second_frame_and_trailing_bytes_are_rejected(self):
        self.write(build()); original=self.path.read_bytes()
        for corrupted in (original[:-1], original+original, original+b"junk"):
            with self.subTest(size=len(corrupted)):
                self.path.write_bytes(corrupted)
                with self.assertRaises((ValueError,zstd.ZstdError)):
                    tool.process(self.path)

    # 思路：解压输出统计包含 tar 头/补零/尾部，不能只累计声明成员数据。
    # 示例：把输出上限降至 1024，只有几字节 raw 的标准 tar 也必须超限。
    def test_absolute_output_budget_counts_headers_and_padding(self):
        self.write(build())
        with patch.object(tool,"MAX_OUTPUT",1024), self.assertRaises(ValueError):
            tool.process(self.path)

    # 思路：tar 结束后隐藏数据不能被忽略，checksum 损坏亦不能被 tar 成功掩盖。
    # 示例：尾部零块改为 X；另一包的 zstd checksum 最后一字节翻转。
    def test_nonzero_tar_tail_and_bad_checksum_are_rejected(self):
        self.write(build()+b"X"*512)
        with self.assertRaises(ValueError):
            tool.process(self.path)
        self.write(build()); compressed=bytearray(self.path.read_bytes()); compressed[-1]^=1
        self.path.write_bytes(compressed)
        with self.assertRaises(zstd.ZstdError):
            tool.process(self.path)

    # 思路：白名单路径同时排除 traversal、Windows drive/UNC、别名和多余成员。
    # 示例：../x、C:/x、\\server、raw/./id/request.bin，即使放在合法包尾也拒绝。
    def test_unsafe_and_unexpected_paths_are_rejected(self):
        for name in ("../x", "C:/x", "\\\\server\\x", f"raw/./{RID}/request.bin", "extra.bin"):
            with self.subTest(name=name):
                info=tarfile.TarInfo(name); info.size=1
                self.write(build(extra=(info,b"x")))
                with self.assertRaises((ValueError,tarfile.TarError)):
                    tool.process(self.path)

    # 思路：在 stdlib 处理扩展内容前拒绝链接、PAX、GNU longname/sparse 等非普通成员。
    # 示例：伪扩展头 size=1 指向 x，不能让 tarfile 先解析扩展体。
    def test_links_and_extension_headers_are_rejected(self):
        for kind in (tarfile.SYMTYPE,tarfile.LNKTYPE,tarfile.XHDTYPE,tarfile.XGLTYPE,tarfile.GNUTYPE_LONGNAME,tarfile.GNUTYPE_SPARSE):
            with self.subTest(kind=kind):
                info=tarfile.TarInfo("extra"); info.type=kind; info.linkname="../x"; info.size=1
                self.write(build(extra=(info,b"x")))
                with self.assertRaises((ValueError,tarfile.TarError)):
                    tool.process(self.path)

    # 思路：重复成员、清单漏/多成员与错误摘要必须阻止发布，并移除本次 staging。
    # 示例：manifest 摘要全 0，extract 失败后输出目录仍不存在。
    def test_manifest_digest_and_member_sets_are_enforced(self):
        cases=(lambda m:m["members"][1].update(sha256="0"*64),
               lambda m:m["members"].pop(),
               lambda m:m["members"].append(dict(m["members"][1])),
               lambda m:m["members"].append({"path":f"raw/{SID}/request.bin","size_bytes":1,"sha256":"0"*64}))
        for change in cases:
            self.write(build(mutate_manifest=change))
            with self.assertRaises(ValueError):
                tool.process(self.path,self.root/"failed")
            self.assertFalse((self.root/"failed").exists())
            self.assertFalse(list(self.root.glob(".kit-history-*")))

    # 思路：payload 坐标只在本 side 内，且有序非重叠，长度累计与声明一致。
    # 示例：offset=6,len=1 越界、倒序、重叠、声明 size=999 都失败。
    def test_invalid_ranges_are_rejected(self):
        for spans,size in (([{"offset":6,"length":1}],1),([{ "offset":4,"length":2},{"offset":0,"length":2}],4),
                           ([{"offset":0,"length":3},{"offset":2,"length":2}],5),([{ "offset":0,"length":1}],999)):
            record,raw=sample(); record["payload_refs"][0].update(ranges=spans,size_bytes=size)
            self.write(build(record,raw))
            with self.assertRaises(ValueError):
                tool.process(self.path)

    # 思路：单行和成员数量限制在解析/读取前检查，避免恶意元数据放大。
    # 示例：MAX_LINE=20 拒绝正常长行；MAX_MEMBERS=2 拒绝第 3 个 raw 成员。
    def test_metadata_and_member_count_limits_are_checked(self):
        self.write(build())
        with patch.object(tool,"MAX_LINE",20), self.assertRaises(ValueError):
            tool.process(self.path)
        with patch.object(tool,"MAX_MEMBERS",2), self.assertRaises(ValueError):
            tool.process(self.path)

    # 思路：源 MIME 不决定可内联，SVG/HTML 必须转义/下载；输出目录已有时不修改。
    # 示例：image/svg+xml 的 <svg onload=...> 不得生成 img 或 script，既有 marker 保留。
    def test_svg_is_not_inlined_and_existing_output_is_preserved(self):
        record,raw=sample(media="image/svg+xml"); raw=b'<svg onload="alert(1)"></svg>'
        record["request"]["length"]=len(raw); record["payload_refs"][0].update(ranges=[{"offset":0,"length":len(raw)}],size_bytes=len(raw))
        self.write(build(record,raw)); output=self.root/"preview"; tool.process(self.path,output,True)
        page=(output/"content"/"index.html").read_text()
        self.assertNotIn("<img",page); self.assertNotIn("<svg",page)
        (output/"marker").write_text("keep")
        with self.assertRaises(ValueError):
            tool.process(self.path,output,True)
        self.assertEqual((output/"marker").read_text(),"keep")

    # 思路：window_size 按字节比较，native max_window_size 按锁定版本实际字节单位设置。
    # 示例：256 MiB 宣告窗口可读，512 MiB 宣告窗口在任何成员解码前拒绝。
    def test_window_limit_accepts_boundary_and_rejects_larger_frame(self):
        raw=build()
        for log,accepted in ((28,True),(29,False)):
            params=zstd.ZstdCompressionParameters.from_level(3,window_log=log,force_max_window=True,
                                                           write_content_size=False,write_checksum=True)
            compressor=zstd.ZstdCompressor(compression_params=params).compressobj()
            frame=compressor.compress(raw)+compressor.flush()
            self.assertEqual(zstd.get_frame_parameters(frame[:18]).window_size,1<<log)
            self.path.write_bytes(frame)
            if accepted:
                tool.process(self.path)
            else:
                with self.assertRaises(ValueError):
                    tool.process(self.path)

    # 思路：空 multipart 字段可用空 ranges 表达，累计长度必须严格为 0。
    # 示例：size_bytes=0/ranges=[] 提取独占创建的空 payload 文件。
    def test_empty_payload_ranges_are_valid(self):
        record,raw=sample(); record["payload_refs"][0].update(ranges=[],size_bytes=0)
        self.write(build(record,raw)); output=self.root/"empty"; tool.process(self.path,output)
        payload=list((output/"content").glob("*-body-*.bin"))[0]
        self.assertEqual(payload.stat().st_size,0)

if __name__ == "__main__":
    unittest.main()
