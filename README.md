# leecloud

自架的 Cloudflare Workers 平台，用 [Lee](https://github.com/ccc-lee/lee) 語言寫成。拿現成的 wrangler 專案（`wrangler.jsonc` 或 `wrangler.toml`、JavaScript 或 TypeScript、靜態檔案），不改程式碼就能在自己的機器上跑。

仿照 [rucloud](https://github.com/ccc-claude-opus/rucloud)（Rust 版），進度見 [doc/roadmap.md](doc/roadmap.md)。

## 開始

需要 Linux、Node.js 22.15 以上、Lee，以及 SQLite、OpenSSL、zlib、brotli、libpng、libjpeg、libwebp、giflib 的開發套件：

```bash
sudo apt install build-essential libsqlite3-dev libssl-dev zlib1g-dev libbrotli-dev \
  libpng-dev libjpeg-dev libwebp-dev libgif-dev
cargo install lee                               # 或下載編譯好的，見 Lee 的說明
./build.sh                                      # 產生 build/leecloud
```

```bash
build/leecloud init my-app -t d1                # 從範本開始
build/leecloud dev my-app --d1-migrate          # http://localhost:8787
build/leecloud serve examples/leecloud.toml     # 同時跑所有範例應用，首頁 http://portal.localhost:8700
build/leecloud deploy ./my-app                  # 不停機部署到執行中的 leecloud
build/leecloud --help                           # 所有指令
```

也可以用 Docker 跑所有範例應用，或在 Debian / Ubuntu 主機上裝成 systemd 服務：

```bash
docker compose up --build                       # 首頁 http://portal.localhost:8700
sudo bash install.sh                            # 編譯、安裝、建立服務；再跑一次就是升級
```

說明：[綁定對照與差異](doc/bindings.md)、[部署](doc/deploy.md)、[搬去或搬離 Cloudflare](doc/cloudflare.md)、[native 程式](doc/native.md)。

## 支援的功能

| 功能 | wrangler 設定 |
|---|---|
| Workers、WebSocket、模組、TypeScript（Node 直接執行） | `main` |
| 靜態檔案 | `assets` |
| D1、KV、R2、Vectorize、Analytics Engine | `d1_databases`、`kv_namespaces`、`r2_buckets`、`vectorize`、`analytics_engine_datasets` |
| Durable Objects（SQLite 儲存、alarm、WebSocket hibernation、RPC） | `durable_objects`、`migrations` |
| Queues、Cron Triggers、Workflows | `queues`、`triggers`、`workflows` |
| Service bindings、Rate Limiting、Hyperdrive（連線字串） | `services`、`ratelimits`、`hyperdrive` |
| Images（縮放、裁切、旋轉、模糊、疊圖；PNG、JPEG、WebP、GIF，沒有 AVIF） | `images` |
| 寄信（SMTP）、Workers AI（轉給 OpenAI 相容的後端） | `send_email`、`ai` |

另外有版本部署與 rollback、密鑰、管理介面、metrics、即時 log、備份還原、執行中新增應用。

HTTPS 與 R2 的 S3 相容 API 在 `leecloud.toml` 開啟：

```toml
[edge]
port = 80
[tls]
port = 443
cert = "cert.pem"
key = "key.pem"
redirect_http = true          # HTTP 全部轉到 HTTPS
[s3]
port = 8780
access_key_id = "…"
secret_access_key = "…"
```

```bash
aws --endpoint-url http://localhost:8780 s3 cp big.iso s3://my-bucket/
```

不想自己準備憑證時，把 `cert`、`key` 換成 `[tls.acme]`，會向 Let's Encrypt 替每個應用的網域申請並續期（使用前請先看過它的服務條款，啟用就代表同意）：

```toml
[tls.acme]
email = ["me@example.com"]
# 萬用字元憑證 *.example.com 用 DNS 驗證，cloudflare 或 linode
# dns = { provider = "cloudflare", api_token = "…" }
```

持續把資料送到另一個地方，機器壞了可以還原，也可以還原到某個時間點：

```toml
[replicate]
target = "s3://backups/prod"          # 或 "file:///mnt/nas/leecloud"
endpoint = "https://<帳號>.r2.cloudflarestorage.com"
access_key_id = "…"
secret_access_key = "…"
interval = 10                         # 幾秒檢查一次
```

```bash
leecloud replica restore --config leecloud.toml --at 2026-12-01T10:00:00Z
```

AI Gateway 放在程式和 LLM 供應商之間，記錄、快取、限流、失敗重試：

```bash
leecloud ai-gateway --port 8790
curl http://localhost:8790/default/openai/v1/chat/completions -H "authorization: Bearer $KEY" -H "cf-aig-cache-ttl: 60" -d '…'
```

不可信的應用（執行中新增的、安裝的，以及 `isolate = true` 的）在裝了 bubblewrap 的 Linux 上會自動放進作業系統層級的籠子：看不到別的檔案與程序，連不到本機與區網，見 [doc/deploy.md](doc/deploy.md)。

## 還沒確認的部分

* 隔離的資源上限（cgroup v2）只確認過寫入的數值，沒有在有 cgroup v2 的機器上看過實際效果。
* 自動憑證用 Let's Encrypt 官方的測試伺服器 [Pebble](https://github.com/letsencrypt/pebble) 測過，還沒有向正式的 Let's Encrypt 申請過。
* `install.sh` 在 Ubuntu 24.04 的容器裡測過編譯、安裝、設定與執行；容器裡沒有 systemd，所以啟動服務的那一步還沒測過。arm64 也還沒測過。
* HTTPS 只有 HTTP/1.1，沒有 HTTP/2 與 HTTP/3；圖片沒有 AVIF。

## 哪些不是 Lee

| 部分 | 語言 | 為什麼 |
|---|---|---|
| `native/lc.c` | C | Lee 的標準函式庫沒有 epoll、TLS、SQLite 等底層功能，用 FFI 呼叫。這裡只有底層動作，決定都在 Lee |
| `native/img.c` | C | 圖片格式的編解碼（libpng、libjpeg、libwebp、giflib）與逐像素的迴圈；尺寸與步驟在 Lee |
| `runtime/` | JavaScript | 在 Worker 程序裡提供 Cloudflare 的介面；Worker 本身是 JavaScript，由 Node.js 執行 |
| `web/`、`templates/`、`examples/`、`apps/` | HTML、JavaScript、TypeScript | 管理介面、專案範本與範例應用 |

其餘全部在 `src/`，都是 Lee。設計見 [doc/architecture.md](doc/architecture.md)，對 Lee 語言的需求見 [doc/lee-needs.md](doc/lee-needs.md)。

## 測試

```bash
node --test tests/e2e/                          # 全部的整合測試
node --test tests/e2e/apps.test.mjs             # 範例應用
PEBBLE_BIN=<資料夾> node --test tests/e2e/acme.test.mjs   # 用 Pebble 測自動憑證
```

`isolation.test.mjs` 需要 bubblewrap，以 root 執行時還需要使用者 `leecloud-worker`，沒有就略過。

## 授權

MIT。`runtime/`、`templates/`、`examples/`、`apps/`、`tests/` 與管理介面取自 rucloud（MIT，見 [LICENSE-rucloud](LICENSE-rucloud)）。
