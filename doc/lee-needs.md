# leecloud 對 Lee 的需求

用 Lee 寫 leecloud 時遇到的限制，與目前的做法。編號是建議的優先順序。

| # | 需要什麼 | 現在怎麼做 | 狀態 |
|---|---|---|---|
| 1 | `Nat.mod` 小數除以大數時不要走大數運算（`UInt64` 的加法每次都會 `% 2^64`） | 不改也能跑，只是慢 | 已送 [ccc-lee/lee#1](https://github.com/ccc-lee/lee/pull/1)：2000 萬次加法從約 6 秒降到 0.04 秒 |
| 2 | 標準函式庫沒有非同步 I/O：同時等很多 socket、計時器與子程序 | `Rt.lee` 自己寫事件迴圈與 `Co`（可等待的計算），底層用 C 的 epoll | 用 FFI 解決 |
| 3 | `Std.Net` 沒有 TLS、Unix socket、非阻塞連線 | C（OpenSSL） | 用 FFI 解決 |
| 4 | 沒有 SQLite、SHA-256、HMAC、gzip、brotli | C（系統的函式庫） | 用 FFI 解決 |
| 5 | FFI 的字串不能含 NUL，也不能傳位元組陣列 | 大塊資料放在 C 的緩衝區，Lee 只拿編號 | 用 FFI 解決 |
| 6 | `do` 裡的 `return` 只能在最外層提早離開，在 `match` 或 `if` 的分支裡不行 | 先算出結果再 `if`，或拆成小函式 | 繞開 |
| 7 | 沒有 `let rec`，`where` 裡的函式不能是 `partial` | 拆成最上層的函式 | 繞開 |
| 8 | 不同命名空間的同名函式（`X.load` 呼叫 `Y.load`）會被當成遞迴 | 改名 | 繞開 |
| 9 | 沒有模組快取：每次編譯都重新檢查所有檔案（一萬行約 4 秒） | 開發時把產生的 C 切開平行編譯 | 可以接受 |
