# 交互历史离线工具

Python 3.9 及以上，依赖锁定为 `zstandard==0.25.0`。建议使用独立虚拟环境：

```bash
python -m venv .venv
# Linux/macOS: source .venv/bin/activate
# Windows PowerShell: .venv\Scripts\Activate.ps1
python -m pip install ./tools/kit_interaction_tool
python -m kit_interaction_tool validate kit-history-UUID.tar.zst
python -m kit_interaction_tool extract kit-history-UUID.tar.zst --out extracted
python -m kit_interaction_tool preview kit-history-UUID.tar.zst --out preview
```

`validate` 检查单个 zstd 帧、checksum、ustar 成员类型和路径、manifest 清单与 SHA-256、JSONL 和 payload ranges，并打印覆盖计数和录制空洞。`extract` 按 ranges 提取 payload，`preview` 生成静态页面。预览入口为 `preview/content/index.html`，原始 side 和提取的 payload 位于输出的 `content/` 子目录。两种输出都要求目标目录尚不存在；完整校验后才发布输出目录。SVG/HTML 等内容仅供下载。

```bash
python -m unittest discover -s tools/kit_interaction_tool/tests -v
```

已在当前 Linux / Python 3.10 环境执行测试；Windows 机器与其他 Python 版本需在目标环境验收。
