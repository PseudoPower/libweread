# libweread 与阅读器集成验收

前两轮的基线分别为 `e88e303` 和 `e9f6744`。首轮的同步、独立构建和批量扫描主路径已通过，第二轮发现的边界问题见文末。按[方案 B](https://github.com/PseudoPower/inkbook/blob/main/docs/integration-weread.md)，SDK 负责协议、存储、进度同步与可选的格式支持。[weread-app](https://github.com/PseudoPower/weread-app/blob/main/docs/reader-integration.md) 负责内容源和用户交互。以下各项均应在没有 `ibreader` 的环境中验证。

## P1 首次同步需要可信的云端基线

[同步记录](../libweread/include/weread/weread_sync.h)用 `known` 和 `base` 表示已确认的云端状态。[同步实现](../libweread/src/storage/wr_sync.c)在缺少基线且远端已有进度时保护远端。复审时，首次从云端位置 600 续读后翻到 610，Provider 入队时丢失了基线，导致远端没变化也被判为冲突。

建议核对或补充现有接口，使调用方能凭已核实的云端进度初始化记录，并显式解决冲突。未确认的书架提示不能授权覆盖远端。由 SDK 冻结待同步记录的基线并校验回执，由 Provider 决定何时提示用户。

在 [test_sync.c](../libweread/tests/test_sync.c) 的模拟服务中记录 GET、POST、回读及重启后的 WRQ 状态。以下偏移按云端 UTF-16 码元计。

| 待验收场景 | 通过条件 |
|---|---|
| 无旧 WRQ，采用已核实的 600，随后入队 610 | 保存并重载后基线仍为 600。远端未变时只 POST 一次 610，读回匹配后推进基线并清除待同步及阻塞标志 |
| 基线未知且远端已有不同位置，或另一设备将 600 更新为 650 | 自动同步不发 POST，保留本地待处理记录并报告冲突。用户明确选择后可继续同步，不能靠清空队列消除冲突 |
| 发送 610 期间本地又翻到 620 | 610 的回执只确认已发送的部分。620 仍待同步，重启后可继续，旧回执不能回滚本地位置 |
| 首次读取失败、提交失败或回读未确认 | 不把失败解释为空进度，不提前清除待同步记录。重试先核对服务端，若目标已生效则不重复提交 |

## P2 恢复 SDK 默认独立构建

[CMake](../libweread/CMakeLists.txt) 和 [Kconfig](../libweread/Kconfig) 在 `e88e303` 默认开启 `WR_WITH_IKB`。单独检出本仓库时，默认 CMake 配置因找不到 InkBook 而失败，[根目录 Makefile](../Makefile) 也沿用该默认值。

`e9f6744` 的 SDK 独立构建已默认关闭格式支持。需要阅读器功能的应用和固件显式开启。关闭时即使设备工程同时包含 InkBook，SDK 也不应添加该组件依赖。

用不同的空构建目录验证，防止 CMake 缓存或相邻仓库掩盖问题。

- [x] 在没有 `inkbook`、`ibreader` 和旧构建缓存的环境中，默认配置和显式 `-DWR_WITH_IKB=OFF` 都能构建 CLI 并通过核心、同步测试。仓库根目录直接执行 `make test` 也通过。
- [x] 仅提供 InkBook，指定 `-DWR_WITH_IKB=ON` 和 `-DWEREAD_INKBOOK_DIR=<源码目录>`，核心、同步和 IKC 测试均通过。显式开启却缺少依赖时，配置阶段给出可操作的提示。
- [x] ESP-IDF 独立 SDK 工程默认无需 InkBook。阅读器配置显式启用 `CONFIG_WR_WITH_IKB=y` 后能编译格式模块。两种配置的公开头文件均无需阅读引擎类型。

## P2 批量查询整本书的章节状态

应用逐章调用 [`wr_ikb_resolve_chapter`](../libweread/src/ikc/wr_ikc.c) 时，每次都会重新打开合并文件并从索引开头查找 UID。对于只有 `book.ikb` 的 1,000 章样本，按每批 8 条计算，逐章查找约需 63,000 次索引读取。这是代码推算，未计文件头、正文和设备缓存。

建议 SDK 提供批量查询，按目录 UID 映射结果，复用 `ikb_scan_index` 一次扫描。保留单章接口供实际打开与随机查询使用。索引校验完成后再发布整批结果。

- [x] 用 1,000 章仅有整书的样本统计单次批量查询。整书只打开一次，索引只顺序扫描一遍。按当前 256 B 分块应为 125 次索引区读取。分开记录文件头和章节元数据，不解码正文或图片。
- [x] 用目录次序与 UID 数值次序不一致的样本，对照单章查询验证结果。独立 `.ikc` 优先于整书切片，整书缺章占位继续查旧缓存。损坏与 I/O 错误不能被当作未下载。
- [x] 模拟索引 CRC 错误和中途读取失败。返回可区分的错误并释放句柄，调用方不会收到一份被标记为完整的部分结果。原子替换整书后重查应读到新版。

## 第二轮复核（`e5a36f6` 已通过验收）

本仓主责 P1-2，配合 P2-1 和 P0-2。以下用例已在没有 `ibreader` 的环境中独立通过（默认 `WR_WITH_IKB=OFF` 与 `make test` 2/2 PASS；`WR_WITH_IKB=ON` 下 `WEREAD_SANITIZE=ON` 与 `OFF` + `-Wframe-larger-than=512` 3/3 PASS），另由 [weread-app](https://github.com/PseudoPower/weread-app/blob/main/docs/reader-integration.md)（`9640299`）验证重开后的页面、目录徽标与书架快照。编号与五仓集成指南 §6.6 一致。

### P1-2 未解析的云端位置被当作本地位置恢复

**实现摘要（`e5a36f6`）**：[weread_sync.h](../libweread/include/weread/weread_sync.h) 新增 `WR_WRQ2_MAGIC`（96 B）、`wr_sync_offset_unit_t`、`local_unresolved`、`cloud_target_pending`、`cloud_target_unit` 与判定辅助函数；已换算记录继续序列化为 92 B `WRQ1` 保持向后兼容，未换算云端目标写为 96 B `WRQ2` 且绝不写 `.wrp` 或把 UTF-16 偏移填入 `local.offset`；`wr_sync_load_position` 仅允许 `!local_unresolved` 参与断电恢复；`wr_sync_adopt_cloud` 遇到磁盘已有 `pending=true` 返回 `WR_ERR_ABORTED` 保护未确认本地进度，`wr_sync_resolve_use_cloud` 授权清除冲突但未换算时仍写 `WRQ2` 不写 `.wrp`。

- [x] 默认关闭 InkBook 时，覆盖无旧位置、已有有效 `.wrp`、已存在待提交记录三种情况（`test_weread_sync` 11/11 PASS）。重启后可取回已采用的云端目标，未换算的 600 不得作为本地字节位置返回或覆盖有效位置。未获用户确认时保留本地待提交记录。
- [x] 开启格式支持时，用 [偏移转换接口](../libweread/include/weread/weread_ikb.h) 验证中文、ASCII 和代理对样本（`test_weread_ikc` 14/14 PASS）。应用对照样本换算后重启可读到字节 1187，基线仍为 600，`known=true`、`pending=false`、`blocked=false`。转换或保存暂时失败后仍能重试。
- [x] 首次采用和显式采用云端均覆盖中断重开。保留有效新 `.wrq` 恢复旧 `.wrp` 的断电用例、600→610 只提交一次、并发翻到 620 不回滚及远端 650 不自动覆盖的回归。

### P2-1 整书校验失败时独立章节仍应可判定

**实现摘要（`e5a36f6`）**：原 `wr_ikb_resolve_chapters_batch[_io]` 保持严格整批事务失败语义；新增 `wr_ikb_resolve_chapters_batch_ex`（输出 `wr_ikb_batch_report_t`），在整书头/CRC/IO 失败时立即关句柄、丢弃全部暂定整书切片，仅发布 Step 1 独立校验的 `.ikc` 结果并将非独立条目置为 `WR_IKC_MISSING` + `book_ikb_err`。

- [x] 原接口仍返回可区分的 `WR_ERR_ARCHIVE` 或 `WR_ERR_STORAGE`，无半批成功、句柄泄漏或临时切片残留。应用通过 `_batch_ex` 独立核实 101 就绪、103 缺图，104 报告错误而不误报为就绪或未下载。
- [x] 错误路径 `book_ikb_opens == 1`（不逐 UID 重开损坏整书）。原子替换为完好整书后重查可读到 104。正常千章样本仍为一次打开、一次扫描、125 次索引区读取。

### P0-2 书架详情响应的完整性由调用方核对

**实现摘要（`e5a36f6`）**：保持 `wr_shelf_fetch_books` 签名不变并在 [weread.h](../libweread/include/weread/weread.h) 明确协议成功与详情完整的边界；[test_core.c](../libweread/tests/test_core.c) 新增 `test_p0_2_shelf_fetch_completeness`（`test_weread_core` 15/15 PASS）。

- [x] 模拟空数组、缺项、重复顶替和等量错误 ID，调用方能识别不完整结果。完整乱序响应可正常核对，解析错误与回调中止仍可识别。保留默认独立构建。
