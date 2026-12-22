# libweread

轻量级、跨平台的微信读书墨水屏协议 C11 核心库，面向 **ESP32-S3（ESP-IDF 5.x）** 与 **树莓派 / Linux / macOS（POSIX）**。

MVP 功能覆盖：
- 微信扫码登录（`/wxticket` -> `open.weixin.qq.com` -> `long.open.weixin.qq.com` -> `/login`）与 `refreshToken` 自动续期（透明处理 `HTTP 401` / `-2012`）
- 书架列举（MCU 友好的两段式 `/shelf/sync?onlyBookid=1` + 分批 `/shelf/syncbook`，以及一次性 `/shelf/sync`）
- 章节目录获取（`/book/chapterInfos`）
- EPUB / TXT 章节下载、解密与解包（`encryptkey` Base64 + AES-128-CBC + PKWARE ZipCrypto + DEFLATE / USTAR TAR）
- 恒定内存流式 XHTML -> UTF-8 纯文本清洗（无需 DOM，不依赖 `libencrypt.so`）

## 目录结构

```text
libweread/
├── CMakeLists.txt              # 双模式：ESP-IDF 组件 & 标准 CMake
├── idf_component.yml           # ESP-IDF 组件清单 (esp32s3)
├── include/weread/
│   ├── weread_types.h          # 错误码、领域结构体、流式回调类型
│   ├── weread_hal.h            # 平台抽象层 (HTTP / KV / 时钟 / 随机数 / 内存)
│   └── weread.h                # 公共 MVP API
├── src/
│   ├── wr_internal.h           # 内部协议与模块声明
│   ├── wr_crypto.c             # SHA-256 / AES-128-CBC / Base64 / ZipCrypto (ESP32 走 mbedTLS 硬件加速)
│   ├── wr_json.c               # 零依赖 C11 JSON 解析与转义编码
│   ├── wr_archive.c            # USTAR TAR + ZipCrypto/DEFLATE ZIP 解包 (POSIX 用 zlib, ESP32 用 ROM miniz)
│   ├── wr_xhtml.c              # 恒定 RAM 流式 XHTML -> UTF-8 清洗器
│   ├── wr_client.c             # 客户端生命周期、公共请求头、错误码映射与自动续期
│   ├── wr_auth.c               # 微信扫码登录 & refreshToken
│   ├── wr_shelf.c              # 书架同步与阅读进度匹配
│   └── wr_book.c               # 章节目录与章节下载解密流式输出
├── ports/
│   ├── posix/                  # macOS / 树莓派 / Linux (libcurl + 文件 KV)
│   └── esp32/                  # ESP32-S3 (esp_http_client + NVS + PSRAM 分配器)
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

## 集成到 ESP32-S3（ESP-IDF 5.x）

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
// 使用 wr_auth_* / wr_shelf_* / wr_book_* ...
```
