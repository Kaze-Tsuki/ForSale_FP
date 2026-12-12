# 壓力測試方法與基準結果（Stress Test）

目標：同時連線 **5000 user**、其中 **2000 active user**（在房間內打遊戲）、
最多 **300 個房間**，server 能撐住且不掉線。

## 工具

- `stress_test.cpp`：epoll load generator，一個 process 驅動數千個 bot
  （不用 thread-per-bot，generator 本身不會先成為瓶頸）。
  - active bot：建房／加入（房主拿到 room id 後同房 bot 才加入）、ready、
    Phase 1 自動出價（最高價 < 5 時 +1，否則 pass）、Phase 2 自動賣最低
    property（沒牌就 pass）、每 10 秒聊天；一局打完自動開下一局
    （`--no-repeat` 可關閉），維持持續負載。
  - 非 active bot：留在 lobby，每 5 秒送 `LIST_ROOM`；同時量測
    request/response RTT 作為延遲指標。
  - 每 5 秒輸出一行進度：連線成功/失敗、房間數、in_game 人數、
    完成局數、錯誤/斷線、封包量、connect 與 list RTT 的 p50/p95/p99/max。
  - 診斷：ERROR_MSG 與 server timeout 通知會記錄 bot/state/action_key/
    inbuf backlog，用來分辨 server 競態與 bot 動作遲到。
- `run_stress_stage.sh`：在同一台主機起全新 server、跑一個階段、
  同步取樣 server 的 CPU / RSS / thread 數 / fd 數 / established 連線數。

```bash
cmake -S . -B build && cmake --build build --target server_app stress_test
# 單階段（server 與 generator 同機）
bash src/test/run_stress_stage.sh stage3_5000 5000 2000 300 90 500
# 或分開跑
./build/src/server/server_app &
./build/src/test/stress_test --host <server-ip> --connections 5000 \
  --active 2000 --rooms 300 --duration 90 --ramp 500 --rounds 7
```

參數：`--connections` 總連線、`--active` 打遊戲人數、`--rooms` 房間數
（active/rooms 每房人數須 ≤ 7，因 `min_users < max_users ≤ 8`）、
`--duration` 秒、`--ramp` 每秒新建連線、`--rounds` 每局回合、
`--chat-interval` / `--list-interval` 秒、`--id-offset` 多個 generator
時區分 bot 名稱。

## 基準測試環境（2026-12-12）

- server：10.0.0.126:8888（Oracle VM），Release build，backlog 4096，
  Release 只寫 warning/error log，lobby/game poll timeout 200 ms。
- generator：agent-vm2（10.0.0.96，2 vCPU / 954 MB RAM），
  同子網 ping 約 0.44 ms，`ulimit -n 65536`。
- 注意 Oracle 映像預設 iptables 只放行 SSH，其餘 REJECT，
  8888 規則必須插在 REJECT 之前（`iptables -I INPUT 1 -p tcp
  --dport 8888 -j ACCEPT`），append 在 REJECT 後面不會生效。
- server process 的 fd limit 必須足夠：若被重設為預設 1024，
  accept 到約 1000 個 fd 就 EMFILE，TCP connect 仍在 backlog 成功、
  但後面的 client 永遠沒被 accept（無 TRANSFER_LOBBY、LIST_ROOM
  無回覆）。server 啟動時會把 RLIMIT_NOFILE soft limit 拉到
  min(hard, 65536)；hard limit 若也只有 1024，需用 systemd
  `LimitNOFILE=65536` 或 `/etc/security/limits.conf` 持久設定。
- 三個階段依序執行，階段間隔 15 秒讓 server 清理上一階段連線；
  每局 rounds=7、ramp=500/s。

## 基準結果（2026-12-12，兩台機器）

| 階段 | 連線 | active | 房間 | 時長 | 連線失敗 | 斷線 | errors | timeout 通知 | connect p50/p95 | LIST_ROOM RTT p50/p95/p99 |
|---|---|---|---|---|---|---|---|---|---|---|
| stage1 | 500 | 350 | 50 | 45 s | 0 | 0 | 0 | 0 | 1.9 / 40.1 ms | 8.8 / 96.9 / 100.8 ms |
| stage2 | 2000 | 2000 | 300 | 60 s | 0 | 0 | 12 | 249 | 4.3 / 38.0 ms | 無 lobby bot（全 active） |
| stage3 | 5000 | 2000 | 300 | 90 s | 0 | 0 | 67 | 558 | 6.8 / 88.1 ms | 92.1 / 997.0 / 3592.4 ms |

各階段細節（games_finished 為 bot 人次計數，非局數）：

- **stage1**：500 連線全建立，in_game 343；累計建房 567、加入 3963、
  games_finished 3619；rx 1,321,682 / tx 82,344 封包；
  connect max 85.8 ms，list RTT n=1350、max 183.8 ms。
- **stage2**：2000 連線全建立，in_game 1931；累計建房 875、
  加入 5822、games_finished 3884；rx 1,635,893 / tx 114,669 封包；
  connect max 1097.3 ms。
- **stage3**：5000 連線全建立，in_game 1898、lobby 3038；
  累計建房 1215、加入 8050、games_finished 6132；
  rx 2,474,152 / tx 216,285 封包；connect max 2098.8 ms，
  list RTT n=48100、max 5088.4 ms。

## 解讀

- **容量達標**：三階段連線全數建立、零失敗、零斷線，遊戲持續
  完成並重開；5000 連線 / 2000 active / 300 房維持 90 秒。
- **errors / timeouts 是過載尾端現象，不是 server 競態**：
  stage2/3 的 ERROR_MSG 都是 IN_GAME 的 stale bid/sell
  （`It is not your turn`、`Bid must be higher`、
  `You do not own that property card` 等），與 server 30 秒回合
  timeout 的 auto-pass/auto-play 通知配對出現：bot 動作被排隊
  延遲拖過 30 秒，server 先代打，遲到的 bid/sell 被正確拒絕。
  真實 client 不會 30 秒不動作；要消掉需 generator 分散/最佳化，
  或 server lobby 改 epoll + nonblocking send。
- **Lobby 延遲是主要瓶頸**：只有 4 條 lobby thread
  （`LOBBY_THREAD_AMOUNT`），stage3 list RTT p50 92.1 ms、
  p95 約 1.0 s、p99 約 3.6 s。改進方向：lobby 改 epoll、
  增加 lobby thread 數、nonblocking send。
- **一房一 thread**：300 房約 305 threads，RSS 仍低；
  房間數再往上（1000+）thread 排程與 poll 喚醒成本會先爆。
- **LIST_ROOM 只回前 36 房**：payload 255 B / RoomInfoBrief 7 B，
  300 房時 client 只看得到前 36 間，需要分頁或只回摘要。
- **16-bit id 迴繞**：`user_id` 與 `room_id` 都是 uint16 序號，
  累計註冊超過 65536 次後 token 會碰撞（rejoin 可能進錯房）；
  長時間營運前要改寬或回收。
