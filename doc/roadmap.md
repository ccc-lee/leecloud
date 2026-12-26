# 路線圖

leecloud 仿照 [rucloud](https://github.com/ccc-claude-opus/rucloud)（Rust），用 [Lee](https://github.com/ccc-lee/lee) 語言重寫。
目標：rucloud 的每個功能都有，`examples/` 與 `apps/` 的每個應用不改程式碼就能跑。

每個版本的驗收方式：`tests/e2e/` 裡對應的測試檔（取自 rucloud，改名後使用）全部通過才推到 `main`。
沒有實際執行過的功能不會標成 ✓。

## 版本

| 版本 | 內容 | 驗收測試 | 狀態 |
|---|---|---|---|
| 0.1 | 閘道、靜態檔案、Worker、WebSocket、所有資料綁定、佇列、排程、Workflows、部署與管理 API、指令列 | runtime、platform、durable-sqlite、sockets、html-rewriter、data、dev、dx、check、deploy、ops、domain、dynamic、install、apps | ✓ |
| 0.2 | S3 相容 API、HTTPS（自備憑證）與轉址、管理 API 走 HTTPS、Images | platform、edge、managed、compat、storage | ✓ |
| 0.3 | ACME 自動憑證（TLS-ALPN-01、DNS-01 萬用字元、on-demand）、持續複寫與還原 | acme、replicate | ✓ |
| 0.4 | AI Gateway、native 程式、作業系統層級的隔離（bubblewrap、cgroup、出口代理） | ai、native、sandbox、isolation | AI Gateway、native ✓；隔離 ○（寫好了，還沒在有 bubblewrap 的機器上跑過 isolation 測試，預設不開） |
| 0.5 | 使用說明（綁定、部署、和 Cloudflare 的差異）、Docker、安裝腳本 | 全部 | ✓（安裝腳本的 systemd 步驟還沒實測） |

## 功能對照

| rucloud 的功能 | 版本 | leecloud 裡的位置 |
|---|---|---|
| 邊緣閘道：依 Host 分派、`[edge]`、`trusted_proxies`、`[domain]`、wrangler `routes` | 0.1 | `Gateway`、`Registry`、`Proxy` |
| 靜態檔案：ETag、304、`run_worker_first`、`not_found_handling`、網址補 `.html` | 0.1 | `Assets` |
| 閘道快取、Cache API、清快取 | 0.1 | `Cache`、`Gateway` |
| gzip / brotli 壓縮 | 0.1 | `Http` |
| Worker 程序池：多程序、熱重載、當掉重開、卡住重開、閒置停止、記憶體上限 | 0.1 | `Pool` |
| Node 權限模型沙箱、Unix socket、每個應用自己的 token | 0.1 | `App`、`Pool` |
| WebSocket（閘道、Worker、Durable Object hibernation、對外連線） | 0.1 | `Gateway`、`runtime/` |
| `wrangler.jsonc` / `wrangler.toml`、`--env`、`.dev.vars`、模組規則、TypeScript | 0.1 | `Config`、`Toml`、`Json`、`runtime/` |
| D1（含 batch 交易、migrations、匯出匯入） | 0.1 | `D1` |
| KV（TTL、metadata、list、匯出匯入） | 0.1 | `Kv` |
| R2（range、條件式讀取、multipart、事件通知、匯出匯入） | 0.1 | `R2`、`Bindings` |
| Durable Objects（KV 與 SQLite 儲存、alarm、RPC、單一實例） | 0.1 | `Durable`、`runtime/` |
| Queues（批次、重試、延遲、DLQ、HTTP pull） | 0.1 | `Queues` |
| Cron Triggers | 0.1 | `Time`、`Background` |
| Workflows | 0.1 | `Workflows` |
| Vectorize、Rate Limiting、Analytics Engine、Hyperdrive（連線字串） | 0.1 | `Vectors`、`App`、`Analytics` |
| Service bindings（fetch、RPC、具名 entrypoint、props） | 0.1 | `Bindings`、`runtime/` |
| 寄信（SMTP）、Workers AI（OpenAI 相容後端、用量上限） | 0.1 | `Email`、`Ai` |
| 部署：版本、不停機切換、rollback、密鑰 | 0.1 | `Deploy`、`Tar` |
| 執行中新增應用 `[dynamic]`、安裝應用 `[install]` 與權限 | 0.1 | `Deploy`、`Admin` |
| 管理 API、管理介面、metrics、health、log 與 tail | 0.1 | `Admin`、`Observe`、`web/` |
| 指令列：dev、serve、init、types、check、d1、kv、r2、deploy、secret、versions、rollback、reload、purge、tail、analytics、backup、restore | 0.1 | `Main`、`Local`、`Remote`、`Init`、`Check` |
| native 程式 `[[native]]` | 0.1 | `Native` |
| R2 的 S3 相容 API（SigV4、presigned、分段上傳、aws-chunked） | 0.2 | `S3`、`Sign` |
| HTTPS、HTTP 轉址、`[admin] host` | 0.2 | `Tls`、`Server` |
| Images（info、transform、draw、output） | 0.2 | `Images`、`native/img.c` |
| ACME、萬用字元憑證（Cloudflare、Linode 的 DNS API） | 0.3 | `Acme`、`Dns` |
| 持續複寫 `[replicate]`、`replica status` / `restore` | 0.3 | `Replica` |
| 隔離 `[isolation]`、出口代理（還沒實測） | 0.4 | `Sandbox`、`Egress` |
| AI Gateway、`ai-gateway` 指令 | 0.4 | `AiGateway` |

## 應用

每個應用都由 `tests/e2e/apps.test.mjs` 在同一個 leecloud 裡實際操作（註冊、下單、貼文、下棋、AI 串流……）。

| 應用 | 需要的功能 | 狀態 |
|---|---|---|
| examples/hello | Worker、依 Host 進入 | ✓ |
| examples/portal | 只有靜態檔案 | ✓ |
| examples/showcase | D1、KV、R2（含 multipart）、Queues、Cron、Durable Object、Vectorize、限流、service binding、HTMLRewriter | ✓ |
| examples/chat | WebSocket、SQLite 型 Durable Object 與 hibernation、兩個 Worker 程序 | ✓ |
| apps/myshop | D1、HMAC cookie、`env_file`、`d1_init` | ✓ |
| apps/friendbook | D1、KV（圖片與計數）、multipart/form-data | ✓ |
| apps/markpedia | D1、`env.ASSETS.fetch` | ✓ |
| apps/map、apps/music | D1、靜態檔案 | ✓ |
| apps/app-builder | D1、對外 fetch 與 SSE 串流、`[dynamic]` 部署成獨立應用 | ✓ |
| apps/boardgame | SQLite 型 Durable Object、WebSocket | ✓ |
| apps/roleplayer | 對外 fetch 與串流、WebSocket 對外連線 | ✓（微軟語音服務要連外網，自動測試沒有涵蓋） |

## 和 rucloud 不同的地方

* 一個執行緒跑整個伺服器（Worker 的 JavaScript 仍在各自的 Node 程序裡），SQLite 的操作直接在這個執行緒做。
* 沒有 HTTP/2（rucloud 的 HTTPS 有）。需要時可以在前面放反向代理。
* WebSocket 壓縮改用 SYNC_FLUSH 結尾，Node 內建的 WebSocket 用戶端連續收多則壓縮訊息才會正確。
* 自動憑證的測試用專案裡的 ACME 測試伺服器（`tests/e2e/acme-server.mjs`，會檢查簽章並真的做驗證），設 `PEBBLE_BIN` 可以改用 Let's Encrypt 的 Pebble。還沒有對正式的 Let's Encrypt 申請過。
* 憑證在剩下三分之一效期時續期，最早到期前 30 天。
* 圖片在另一個程序裡處理：大圖不會卡住伺服器，格式有問題的圖也不會讓它當掉。WebP 有有損壓縮（rucloud 只有無損）。
* 沒有收 rucloud 的 `sites/`（作者的個人網頁）。
