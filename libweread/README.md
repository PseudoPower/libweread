# libweread

轻量级、跨平台的微信读书墨水屏协议 C11 核心库，面向 **ESP32-S3（ESP-IDF 5.x）、ESP32-S31（ESP-IDF 6.1）** 与 **树莓派 / Linux / macOS（POSIX）**。

MVP 功能覆盖：
- 微信扫码登录（`/wxticket` -> `open.weixin.qq.com` -> `long.open.weixin.qq.com` -> `/login`）与 `refreshToken` 自动续期（透明处理 `HTTP 401` / `-2012`）
- 书架列举（MCU 友好的两段式 `/shelf/sync?onlyBookid=1` + 分批 `/shelf/syncbook`，以及一次性 `/shelf/sync`）
- 单书阅读进度查询（`wr_book_get_progress`），保留章节 UID、章内偏移、百分比和更新时间。查询失败不清除调用方记录，只有明确的空数据才表示没有进度。
- 他人的划线、想法和回复（`weread_notes.h`），只读。`wr_ikb_chapter_ranges` 把服务器的 `range` 换算成 `.ikc` 正文的字节偏移。已用真实账号核对（2027-01，TXT 格式书除外），缺少的字段按 0 或空处理。
- 章节目录获取（`/book/chapterInfos`）
- EPUB / TXT 章节下载、解密与解包（`encryptkey` Base64 + AES-128-CBC + PKWARE ZipCrypto + DEFLATE / USTAR TAR）
- 恒定内存流式 XHTML -> UTF-8 纯文本清洗（无需 DOM，不依赖 `libencrypt.so`）
- 可选的书架和目录 JSON 快照、JPEG / PNG 封面和章节插图缓存
- 图文接口按块输出正文，按文档顺序报告图片的 UTF-8 字节偏移和缓存键
- 可选的排版元素回调可区分段落、标题、换行、文本范围、普通插图、行内小图和脚注

## 与 InkBook 和阅读引擎的边界（方案 B）

首次进度同步、独立构建与批量目录查询的复现步骤和通过条件见[方案 B 集成验收](../docs/plan-b-acceptance.md)。

按[五仓集成指南 D2、D4](https://github.com/PseudoPower/inkbook/blob/main/docs/integration-weread.md)，`libweread` 独立提供协议、目录、章节缓存和进度同步能力。CLI、下载器和 Web 客户端无需引入 `ibreader`。以下是集成目标和验收条件。

| 构建配置 | 预期行为 |
|---|---|
| 关闭 `WR_WITH_IKB` | 保留原有离线格式和 API。没有 InkBook 或阅读引擎的源码、头文件和库时，仍能构建并运行离线测试 |
| 开启 `WR_WITH_IKB` | 新增对 `inkbook` 中 `libikb` 的依赖，支持章节展开、迁移与整书合并。单独使用 SDK 仍无需 `ibreader` |

两种配置下，公共接口都使用书籍、版本、章节 UID 和文本偏移等数据，不暴露 `rd_source_t`、`rd_session_t` 或 Provider 类型。SDK 负责缓存查找、文件发布、进度换算和离线队列。调用方可以区分尚未缓存、读取失败与数据损坏。

[`weread-app`](https://github.com/PseudoPower/weread-app/blob/main/docs/reader-integration.md) 维护 `rd_source_weread`，把上述结果映射为阅读器事件。缺章任务调度、会话重载和页面刷新都在 SDK 外处理。

## 目录结构

```text
libweread/
├── CMakeLists.txt              # 双模式：ESP-IDF 组件 & 标准 CMake
├── idf_component.yml           # ESP-IDF 组件清单 (esp32s3, esp32s31)
├── include/weread/
│   ├── weread_types.h          # 错误码、领域结构体、流式回调类型
│   ├── weread_hal.h            # 平台抽象层 (HTTP / KV / 时钟 / 随机数 / 内存)
│   ├── weread_reader.h         # 章节选项、图文回调、排版元素和 XHTML 清洗器
│   ├── weread_offline.h        # 独立章节与插图缓存、文件校验
│   ├── weread_epub.h           # 生成 EPUB、本地目录和资源读取
│   └── weread.h                # 统一公共入口
├── src/
│   ├── core/                   # 客户端生命周期、缓冲区、内部声明
│   ├── api/                    # HTTP、登录、书架、章节目录
│   ├── download/               # 章节下载解包、封面和图片资源解析
│   ├── reader/                 # XHTML 流式清洗与排版元素
│   ├── epub/                   # EPUB 3 写入、ZIP32 校验和按章读取
│   ├── storage/                # 账号隔离、JSON 快照和临时文件写入
│   └── utils/                  # 归档格式、协议编码、JSON 工具
├── ports/
│   ├── posix/                  # macOS / 树莓派 / Linux (libcurl + 文件 KV)
│   └── esp32/                  # ESP32-S3 / S31 (esp_http_client + NVS + PSRAM 分配器)
├── examples/cli_reader/        # 桌面 / 树莓派联调 CLI
└── tests/test_core.c           # 全离线单元测试 + Mock HAL 端到端测试
```

## 在 macOS / 树莓派 / Linux 上编译与测试

前置依赖：`cmake`、`zlib`、`libcurl`（树莓派 / Debian 安装：`sudo apt install cmake build-essential libcurl4-openssl-dev zlib1g-dev`）。

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## CLI 联调工具用法

```bash
# 查看设备 ID 和登录状态
./build/weread_cli status

# 微信扫码登录（生成二维码图片后用微信扫码）
./build/weread_cli login --qr-out qr.png

# 列举书架（默认两段式分批同步，也可加 --full）
./build/weread_cli shelf

# 列举某本书的章节目录
./build/weread_cli chapters <bookId>

# 下载、解密并打印章节正文（加 --raw 输出原始 XHTML）
./build/weread_cli read <bookId> <chapterUid> --format epub --version <version>
```

## 集成到 ESP32-S3 或 ESP32-S31

将 `libweread` 目录放到项目的 `components/libweread/` 下即可（`CMakeLists.txt` 会自动检测 `ESP_PLATFORM` 并注册为 ESP-IDF 组件）：

```c
#include "weread/weread.h"
#include "wr_hal_esp32.h"

// 在 Wi-Fi + SNTP 对时 + nvs_flash_init() 完成后：
wr_hal_esp32_cfg_t ecfg = { .nvs_namespace = "weread", .use_psram = true };
wr_hal_esp32_t *esp_hal = wr_hal_esp32_create(&ecfg);

wr_hal_t hal;
wr_hal_esp32_fill(esp_hal, &hal);

wr_client_t *client = wr_client_create(&hal, NULL);
// 在同一工作任务中使用 wr_auth_* / wr_shelf_* / wr_book_* ...
wr_client_destroy(client);
wr_hal_esp32_destroy(esp_hal);
```

在 ESP-IDF 中启用 TLS 根证书包。使用零初始化的 HAL 配置，在内部 RAM 栈的任务串行执行 NVS 操作。设备标识和会话会从 NVS 自动恢复，退出调用 `wr_client_logout_local()`。NVS 的静态加密由宿主固件配置。

ESP-IDF 6 使用 PSA API。可选 `cancelled` 回调允许提前结束传输，`socket_changed` 会在建立连接后报告套接字，在清理前报告 -1。调用方可在持锁核对套接字后用 `shutdown` 打断长轮询，连接的关闭和释放始终由发起请求的任务负责。固件可通过 `wr_book_cover_key()` 获取封面缓存键，离线只保存该键并调用 `wr_image_read()`，避免写入签名 URL。

## 图文阅读与本地缓存

在第一次请求书架前配置缓存。桌面端传入现有的私有目录。ESP32-S3 端先挂载 SD 卡并创建目录，例如 `/sdcard/weread`。使用 FatFS 时启用长文件名，建议用堆分配长文件名缓冲，文件名至少支持 42 个 ASCII 字符。缓存使用标准文件操作和 ESP-IDF VFS。调用方负责挂载、对时和串行调度，同一目录同时只使用一个写入客户端。设备 ID 和会话凭据继续使用 HAL 的 KV 接口。

```c
// client 已完成登录或从 KV 恢复会话
wr_err_t rc = wr_client_set_cache_dir(client, "/sdcard/weread");
if (rc != WR_OK) return rc;
wr_client_set_metadata_max_age(client, 300000);  // 5 分钟，传 0 强制联网

// book 和 chapter 分别来自书架和目录回调，需保留 cover 和 tar 字段
wr_reader_t reader = {
    .on_text = handle_text,      // wr_data_cb，可能收到部分 UTF-8 字符
    .on_image = handle_image,    // wr_image_cb，保存引用时复制 key 和 alt
    .ctx = page
};
wr_download_opts_t opts = {0};
rc = wr_book_read_elements(client, &book, &chapter, &opts, &reader, handle_element);
```

图文接口适用于 EPUB 章节，原有 `wr_book_download_chapter` 仍可用于纯文本、原始 XHTML 和 TXT。调用方可同时提供 `on_raw` 保留源码。图文接口先输出正文，再按文档顺序调用 `on_image`。图片位置 `text_offset` 是相对于 `on_text` 的 UTF-8 字节偏移，多个图片可以共享同一个偏移。缺图返回 `WR_IMAGE_MISSING` 和空键。使用 `wr_image_read(client, key, callback, ctx)` 按块读取图片，封面可通过 `wr_book_cover` 获取键。图像解码、灰度转换和屏幕绘制由调用方处理。

### 排版元素

`wr_book_read_elements` 在解析过程中调用 `bool handle_element(const wr_element_t *e, void *ctx)`，与其他回调共用 `reader.ctx`。返回 `false` 中止读取。需要保留的字符串必须在回调返回前复制。原有 `wr_book_read_illustrated` 入口仍可用，等价于让元素回调为 `NULL`，保留原有图片行为。

- `WR_ELEMENT_PARAGRAPH_BEGIN` 或 `WR_ELEMENT_HEADING` 打开文本块，标题的 `level` 为 1 到 6。`WR_ELEMENT_PARAGRAPH_END` 关闭文本块。块内显式换行用 `WR_ELEMENT_LINE_BREAK`。
- `WR_ELEMENT_TEXT` 的 `offset` 和 `length` 对应整个 `on_text` 字节流中的连续 UTF-8 内容。纯文本中的段落分隔符由结构事件表示，渲染时只读取文本元素指向的范围。
- `WR_ELEMENT_FOOTNOTE` 对应带独立 `qqreader-footnote` 类名的图片。原地解码 `alt` 为 `note`，作为普通文字展示。该标记不消耗图片索引，也不会触发单独的图标请求。
- `WR_ELEMENT_INLINE_IMAGE` 对应 `s-pic`，普通插图用 `WR_ELEMENT_IMAGE`。两者的 `image_index` 均按后续 `on_image` 回调从 0 编号。可选的 `class_name`、`width` 和 `height` 仅为提示，渲染端应限制尺寸并忽略未识别的样式。
- C 端只保存当前标签的属性和待解析的图片引用，不构建整章元素树。单个图片标签的属性区最多 4095 字节，超过时跳过该标记并继续输出正文。Web 端的三种图片显示方式共用同一份章节结果。

### 图片资源与缓存限制

- 从 XHTML 识别 `img src`、`data-src` 和 SVG 中的 `image href`、`xlink:href`，根据 XHTML 条目所在目录解析相对路径。仅读取其中引用的位图。
- 优先复用缓存或读取 ZIP 内资源。缺图时按目录中的 `tar` 取未压缩 TAR，按文件名匹配 `wrepub` 资源。允许的 HTTPS 资源地址还可单独获取。仅目录提供的官方图片包地址（`https://res.weread.qq.com/wrco/`）首跳使用登录态。单图、封面和跳转请求均不携带会话头。库逐跳校验 HTTPS 域名，最多跟随两次跳转。自定义 HTTP HAL 也要遵守 `req->no_redirect`。
- 独立图片包写入临时文件，提取后删除。单图及单个 ZIP 条目上限 8 MiB，ZIP 总展开量和 TAR 包各限 32 MiB，每章最多记录 256 个插图引用，单图回退最多 8 次。缓存写入使用 `.part` 文件，完成同步后再改名。遇到坏图可以重新获取，不保证 FatFS 断电时保留旧副本。
- 目前章节响应仍整包接收，上限 4 MiB。图文接口按块解压并落盘，未在库内创建全尺寸像素缓冲。元数据使用按请求保存的 JSON 快照，读取时仍需在内存中解析单份响应。建议在 S3 上使用 PSRAM，分批获取书架，并在实机上测量堆和任务栈余量。
- 自动清理暂未实现。JSON、图片和 EPUB 均按明文保存。切换账号后旧缓存保留在各自的目录中。更新库后应重新编译使用公共结构体的程序。

### 章节资源和整书 EPUB 的边界

本机用一个免费试读章节验证过完整的图片链路。目录的 `tar` 指向官方图片包，正文的 `img` 使用独立的 `wrepub` 地址。按包内文件名能匹配到 JPEG。重复读取命中本地图片缓存。同一插图也可通过受限的 HTTPS 跳转单独取得。此样本只验证了一种真实资源布局。ZIP 内嵌 PNG、相对路径和 SVG 内的位图引用由离线样例验证。

## 按章离线缓存

登录并调用 `wr_client_set_cache_dir` 后，调用方可以一次只处理一个 UID。请求使用 `offline=1`，不启用试读。遇到付费限制、保护标记、图片不完整或写入失败时返回错误，不会覆盖已提交的章节。

```c
uint32_t bytes, crc;
wr_err_t rc = wr_offline_save(client, &book, &chapter);
if (rc == WR_OK)
    rc = wr_offline_stat(client, &book, chapter.chapter_uid, &bytes, &crc);
if (rc == WR_OK)
    append_receipt(chapter.chapter_uid, bytes, crc);
```

- `append_receipt` 由调用方提供。Go 服务用 JSON 保存目录，按行追加 JSON 提交记录，重启后忽略残缺行，续传时比较 `wr_offline_stat` 返回的大小和 CRC32。固件可在 SD 卡上保存目录和记录，逐条读取，按 UID 对照，避免持有整本书的正文。桌面的任务调度和 JSON 管理代码在 `backend/internal/server/`。
- 一个 `.wrc` 文件对应账号、书籍、版本、格式、章节 UID。文件采用 ZIP32 STORE，只有本章规范化的 XHTML 和插图，脚注文字保留在正文内。写入时只打开章节临时文件和中央目录临时文件，图片处理还需要额外句柄。资料完整并通过回读后才改名。文件为明文，应妥善保管 SD 卡。
- `wr_offline_read_chapter` 的参数和回调形式与 `wr_epub_read_chapter` 相同。图片来源为 `WR_IMAGE_OFFLINE`，按需调用 `wr_offline_read_image(client, &book, uid, key, on_data, ctx)`。无图模式可跳过此调用。读取和校验接口都不访问网络，回调结果在成功返回前为暂定值。调用方可通过 `wr_offline_key()` / `wr_offline_path()` 与 `wr_epub_key()` 获取稳定的本地存储键和路径，并通过 `wr_image_probe_size()` 在不解码像素的情况下读取 PNG/JPEG 尺寸。
- ESP32-S3 使用 PSRAM 和支持长文件名的 SD 卡。缓冲区按 4 KiB 分块复制与校验，单章最多 256 个图片引用。下载时仍需暂存单章响应，默认上限 4 MiB，可在编译 C 库时定义 `WR_CHAPTER_ARCHIVE_MAX_CAP` 调低字节上限。不要并行下载多章。桌面测试 `TestOfflineMemoryByChapter` 持续写入 512 份 18,000 字节的重复正文，检查 HAL 峰值及释放情况。该测试不覆盖实机 TLS、任务栈、图像解码、显示缓冲与文件系统开销。

## 整书写入与本地读取

登录并设置缓存目录后，逐章提交完整目录。目录可先暂存到 SD 卡，避免下载时继续持有原始目录响应。一个客户端同时只使用一个写入器。

```c
wr_epub_writer_t *writer = NULL;
wr_err_t rc = wr_epub_begin(client, &book, chapter_count, &writer);
if (rc != WR_OK) return rc;
for (size_t i = 0; i < chapter_count; i++) {
    wr_chapter_t ch;
    if (!next_chapter(&ch)) { wr_epub_abort(writer); return WR_ERR_ABORTED; }
    rc = wr_epub_add(writer, &ch);
    if (rc != WR_OK) { wr_epub_abort(writer); return rc; }
}
return wr_epub_finish(writer);
```

`next_chapter` 由调用方提供，按阅读顺序填入章节 UID、标题和图片包地址。两个终止函数都会释放写入器。仅处理能完整获取且允许归档的未加密 EPUB / TXT。遇到加密保护、需要购买、资源不齐或超限会失败。使用已有排版元素生成独立 XHTML 和统一 CSS，内嵌可用封面、JPEG / PNG、脚注与返回链接。暂不保留原版 CSS、字体和复杂布局。

- `wr_epub_path` 返回当前账号和书籍版本对应的路径。同目录的 `.part`、`.dir`、`.toc` 和 `.end` 用于暂存数据。完成后同步并核对 ZIP 记录和 CRC，再通过改名发布。文件系统不支持覆盖改名时会保留旧文件并报告写入失败。断电留下的临时文件不会作为成书打开。
- `wr_epub_catalog` 按条回调目录，`wr_epub_read_index` 可分块取出 `META-INF/weread.json`。索引包含书籍信息和章节顺序，不包含会话、远端资源地址或正文。常规 EPUB 阅读器通过 `content.opf` 和 `nav.xhtml` 导航。
- `wr_epub_read_chapter` 接收章节 UID、`wr_reader_t` 和非空的 `wr_element_cb`，直接解析目标 XHTML。图片的 `source` 为 `WR_IMAGE_EPUB`，需要显示时再用 `wr_epub_read_image` 分块读取对应的 `key`。本地接口不访问网络。CRC 在读取结束时校验，出错时丢弃已回调的数据。
- C 本地读取器支持本库生成的 ZIP32 STORE 文件。每次从中央目录定位一个条目，顺序查找耗时随条目数增加。文件小于 2 GiB，最多 65,534 个 ZIP 条目，索引上限 16 MiB。未压缩存储便于按章访问，会占用更多 SD 卡空间。
- 在 ESP32-S3 上启用 PSRAM，使用支持长文件名的 SD 卡。写入期间常驻四个文件，还要为资源临时文件、图片包和读图留出句柄，建议为这个任务预留至少八个文件句柄。ZIP 复制与本地读取使用 4 KiB 块。写入器只保存当前章最多 256 个图片引用，目录和尾注暂存于磁盘。下载侧仍会暂存单章响应，最大 4 MiB。
- 桌面测试 `TestEPUBMemoryByChapter` 用 512 章、每章 18,000 字节的重复文本检查 HAL 分配峰值是否随章节数增长。统计不包含 Go、stdio、TLS、解压库内部申请和任务栈，不能作为板端总内存估计。
