# 架構

```mermaid
flowchart LR
  C[使用者] --> G["閘道（Lee）<br/>HTTP、WebSocket"]
  G -- 比對到檔案 --> A[靜態檔案]
  G -- 其他 --> P["Worker 程序<br/>（Node.js × N）"]
  P -- "env.DB、env.KV…<br/>Unix socket + token" --> B["綁定 API（Lee）"]
  B --> S[("SQLite 與檔案<br/>D1、KV、R2、DO、佇列…")]
  T["排程、佇列、鬧鐘（Lee）"] --> P
  M["管理 API（Lee）"] --> G
```

## 三種語言各做什麼

| 語言 | 位置 | 做什麼 |
|---|---|---|
| Lee | `src/` | 所有邏輯：事件迴圈、HTTP 伺服器與用戶端、閘道、設定檔解析（JSON5、TOML）、每一種綁定、排程、佇列、部署、管理 API、指令列 |
| C | `native/lc.c` | 只有 Lee 做不到的底層：系統呼叫（socket、epoll、程序、檔案）、位元組緩衝區，以及呼叫 SQLite、OpenSSL、zlib、brotli。不含任何決策 |
| C | `native/img.c` | 圖片格式的編解碼與逐像素的迴圈；尺寸、步驟、顏色都在 `Images.lee` 決定 |
| JavaScript | `runtime/` | 在 Worker 程序裡執行，提供 `env.DB`、`WebSocketPair`、`HTMLRewriter` 等 Cloudflare 的介面，轉成對綁定 API 的呼叫 |

Worker 的程式碼本來就是 JavaScript，需要一個 JavaScript 引擎，所以用 Node.js。`runtime/` 取自 rucloud（MIT 授權，見 `LICENSE-rucloud`）。

## Lee 這邊的分層

* `Rt`：緩衝區、`Co`（會等待、會失敗的計算）、計時器、事件迴圈。整個伺服器在一個執行緒，兩次等待之間不會被打斷，所以不需要鎖。
* `Conn`、`Http`：連線、HTTP/1.1 的伺服器與用戶端，內容都是串流。
* `Json`、`Toml`、`Config`：設定檔。
* `Proc`、`Pool`：子程序與 Worker 程序池。
* `Db`、`D1`、`Kv`、`R2`、`Durable`、`Queues`、`Vectors`、`Analytics`、`Workflows`、`Email`、`Ai`：綁定。
* `App`：一個應用的一個版本；`Slot`：應用的名稱，換版本時換掉裡面的 `App`。
* `Gateway`、`Registry`、`Bindings`、`Background`、`Deploy`、`Admin`、`Server`：把上面組成伺服器。

## 請求怎麼走

1. 閘道依埠或 Host 找到應用。
2. 靜態檔案直接回應，不經過 JavaScript。
3. 其他請求從 Unix socket 交給一個 Worker 程序；同一個 Durable Object 永遠交給同一個程序。
4. Worker 用綁定時，經另一個 Unix socket 呼叫綁定 API，帶著應用自己的 token。
