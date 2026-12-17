# SQLite + 本地文件历史后端

阶段 A、B 的运行后端为 `sqlite_local`，内容交付为 `proxy`。阶段 C/D 的 PostgreSQL、S3 和 presigned URL 不在本次实现中。

普通开发启动沿用 `./bin/kit_protocol_test_platform`。配置库路径可以通过 `KIT_CONFIG_DB_PATH` 指定；历史默认写入工作目录下的独立 `history/`。历史数据库、对象、归档和 staging 必须位于同一个受控根目录和文件系统；历史根目录要求当前用户拥有且不可被组/其他用户写入。现有用户未提交的配置和数据库不应覆盖。

```bash
KIT_CONFIG_DB_PATH=/absolute/config/kit.sqlite \
KIT_HISTORY_DB_PATH=/absolute/history/history.sqlite \
KIT_HISTORY_OBJECT_ROOT=/absolute/history/objects \
KIT_HISTORY_EXPORT_ROOT=/absolute/history/exports \
KIT_HISTORY_TEMP_ROOT=/absolute/history/tmp \
./bin/kit_protocol_test_platform
```

可覆盖参数：`KIT_HISTORY_SESSION_QUOTA_BYTES`、`KIT_HISTORY_SESSION_QUOTA_RECORDS`、`KIT_HISTORY_USER_SEALED_QUOTA_BYTES`、`KIT_HISTORY_GLOBAL_CAPACITY_BYTES`、`KIT_HISTORY_QUEUE_MAX_RECORDS`、`KIT_HISTORY_QUEUE_MAX_BYTES`、`KIT_HISTORY_EXPORT_MAX_BYTES`、`KIT_HISTORY_EXPORT_MAX_RECORDS`、`KIT_HISTORY_EXPORT_ZSTD_LEVEL`、`KIT_HISTORY_EXPORT_TTL_SECONDS`。当前仅支持 `KIT_HISTORY_EXPORT_CONCURRENCY=1`。归档容器使用 vcpkg 管理的 libarchive 3.8.7；压缩使用已有 zstd，默认等级 3 并开启帧 checksum。

启动测试服务后创建录制会话；手动结束录制后，在下一条交互到达时才创建新会话。暂停先关闭接纳并排空，再提交 paused。pending/running 导出保护源会话，完成后的归档可独立保留到 TTL。服务端数据为滚动暂存，长期保留应下载 `.tar.zst`。

浏览器从侧栏“交互历史”进入，可输入项目 ID；协议项页还有携带项目 ID 的入口。支持会话控制、配额/覆盖/gap 展示、记录筛选/复合游标、详情和 payload 预览、按 ID 或筛选导出、下载和删除归档。内容预览限制前缀，服务端固定路由下载提供完整内容。通知每 7.5 秒轮询，隐藏页面暂停。

## 健康与监控

- `/health/live`：主 HTTP loop 能正常响应。
- `/health/ready`：HTTP 服务可用时返回 200；历史异常通过 `degraded=true` 报告，避免仅历史故障触发不可服务判断。
- `/api/admin/interaction-history/capacity`：管理员查看后台缓存的容量，不在每次 HTTP 请求中扫描磁盘。
- `/api/admin/interaction-history/metrics`：管理员查看接纳/成功/失败累计数、队列记录数、实际 retained bytes、最老在途年龄、丢弃/未上报数、两个 worker 状态、最近 reconcile 时间、导出成功/失败数。
- `/api/notifications/summary`：当前用户的会话状态、配额、gap、draining、导出事件和容量降级。

监控还包含按原因的丢弃和 gap 数、按状态的会话/任务数、各会话用量、pending 数和最老年龄、环形覆盖与孤儿 tmp 清理累计数，以及对象写入、SQLite 事务和归档耗时。延迟的七个非累计桶依次为 `<=1ms / <=10ms / <=100ms / <=1s / <=10s / <=60s / +Inf`，同时提供 count、sum_seconds 和 max_seconds；SQLite 计时包括取得写事务的等待以及回滚尝试。并发快照允许各计数有短暂采样偏差。累计计数器按进程/DAO 实例重启清零，状态数和 gap 数为当前数据库中的 gauge。容量和对象目录探测在后台更新，readiness 使用缓存并检查 worker 状态。此版提供 JSON 监控接口。

## 容器构建和运行

已有 Linux 编译结果后，用以下命令生成全新的构建上下文，脚本收集运行库和静态资源，不复制配置数据库、日志或历史数据：

```bash
python3 deploy/history/prepare_image.py --output /tmp/kit-image
# 将下面两个变量设置为实际的镜像版本或 digest。
docker build --build-arg KIT_RUNTIME_BASE="$KIT_RUNTIME_BASE" -t "$KIT_IMAGE" /tmp/kit-image
KIT_IMAGE="$KIT_IMAGE" docker compose -f deploy/history/compose.yaml up -d
```

基础镜像须提供与编译环境匹配的 glibc ABI，使用固定版本/digest；不填虚构 digest。上下文内同时包含 curl 及其动态依赖，用于 healthcheck。镜像将数据目录预创建并赋予 UID/GID 10001，named volume 首次挂载保留这些目录权限。已有 volume 应由运维按该 UID 预授权。镜像只读，日志走 stdout，`/tmp` 可写。

`compose.yaml` 将配置库和历史分别放入 named volume。Windows Docker Desktop 应保留此布局，避免映射 Windows 文件目录；还需实际核对端口范围和 VHDX 占用。HTTPS 证书需按部署环境注入，模板不打包开发机私钥。运行环境如需要管理员初始化，应使用项目现有 bootstrap 配置。

当前环境没有 Docker；仅执行了 `prepare_image.py` 构建上下文生成。镜像构建、容器启动、Windows Docker Desktop 连通性和目标 Windows/Python 版本不作为已通过的验证。

## 本轮验证

构建只开启历史和受影响模块的测试选项，复用已安装的 vcpkg 依赖；没有开启全量后端测试。核心 CTest 目标如下：

```bash
cmake --build build --target kit_protocol_test_platform \
  test_history_foundation test_history_storage test_history_dao test_history_capture \
  test_history_repository test_tar_writer test_http_message test_http_server test_multiform \
  test_protocol_interaction test_web_protocol_interaction test_custom_project_server \
  test_runtime test_project_runtime_manager -j4
ctest --test-dir build --output-on-failure
python -m unittest discover -s tools/kit_interaction_tool/tests -v
cd web
npm run check:syntax
npm test
npm run test:e2e:mock
```

测试覆盖异常发布、同长度损坏、事务与配额幂等、队列丢弃/排空/运行代号隔离、导出快照保护、artifact 恢复/TTL、权限和有限流式 HTTP、恶意归档与预览。新测试附有测试思路和示例。前端浏览器错误产物保留在 `web/test-result/`，不提交生成文件。

跨语言真实集成测试：

```bash
# 安装离线工具后执行；需要允许本地 socket。
python tests/integration/test_history_archive.py
```

测试只在 `/tmp` 的 SQLite backup 副本上操作，验证 HTTP 捕获、暂停排空、payload、导出、Python validate/extract/preview、源删除后归档保留和 SIGTERM。失败证据保留在该次 `/tmp/kit-history-archive-integration-*`；成功后清理临时目录。

2026-12-11 最终验证结果：应用和所选测试目标编译通过；14 个 CTest 目标共 294 个 GTest 用例通过；JavaScript 语法检查通过；Vitest 12 个文件共 204 个用例通过；Chromium Mock 38 个用例通过；离线工具 13 个用例通过；真实应用与离线工具的归档集成用例通过。`git diff --check` 通过。测试进程均已结束，临时应用没有遗留监听服务。

本轮停止条件为编译与单元测试通过。目标环境中的 Docker 运行、Windows/Python 组合、完整运维故障演练和真实大样本吞吐/压缩等级基准尚未验收；V3 完成清单中对应环境项保持未勾选。
