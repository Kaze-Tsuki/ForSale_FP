# 壓力測試方法（Stress Test）

目標：同時連線 **5000 user**、其中 **2000 active user**（在房間內打遊戲）、
最多 **300 個房間**，server 能撐住且不掉線、不出錯。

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

## 拓撲與限制（2026-12-12 實測）

- server 跑在 agent-vm2（kazetsuki-svm3，2 vCPU / 954 MB RAM，
  `ulimit -n 65536`），generator 也跑在同一台（loopback）。
  原因：Muse VM 的對外 TCP 被 proxy 擋下，連不到 vm2 的 8888；
  反過來 Muse VM 也沒有 public IP 可讓 vm2 連入。
  **因此 server 與 generator 共用 2 顆 vCPU，量到的延遲是悲觀值**；
  真實部署（client 分散在外）server 可用滿整台。
- 部署注意：server process 的 fd soft limit 必須先拉高
  （預設 1024 連 2000 連線都撐不住）；`listen` backlog 目前是 100，
  連線 ramp 500/s 時 connect p95 已到 ~1.2 s。
- generator 在單機 fd hard limit 4096 的環境（如 Muse VM）最多約
  3800 連線，要拆兩個 generator process / 兩台主機。

## 分階段結果（2026-12-12，agent-vm2，Release build）

| 階段 | 連線 | active | 房間 | 時長 | 結果 |
|---|---|---|---|---|---|
| stage1 | 500 | 350 | 50 | 45 s | 0 失敗/斷線/錯誤，server CPU ~58%，RSS ~5 MB |
| stage2 | 2000 | 2000 | 300 | 60 s | 0 失敗/斷線/錯誤，CPU ~136%，RSS ~10 MB，threads ~305 |
| stage3 | 5000 | 2000 | 300 | 90 s | 0 失敗/斷線/錯誤，CPU ~146%，RSS ~12 MB，threads ~305，fds 5004 |

stage3 細節（修正 generator 自身 O(rooms×bots) 掃描後重跑）：

- 5000 連線全部建立並維持 90 s（established 全程 5000），
  2000 active 在 300 房持續打完又重開（90 s 內完成約 740 局×7 人），
  lobby 3000 人每 5 秒 list 一次。
- connect：p50 92 ms、p95 1199 ms（ramp 500/s、backlog 100 是主因）。
- LIST_ROOM RTT：p50 391 ms、p95 909 ms、p99 1187 ms ——
  功能撐得住，但 lobby 延遲明顯偏高（見下）。
- server log 90 s 寫了約 11 MB（每封包 printf + fflush）；
  改導向 /dev/null 對照組延遲相近，printf 不是主瓶頸。

## 瓶頸與風險

1. **Lobby 延遲**：只有 4 條 lobby thread（`LOBBY_THREAD_AMOUNT`），
   每條 poll 約 750 個 fd 並逐封包 printf/fflush；3000 個 lobby user
   每 5 秒 list 一次就把 RTT 推到 p50 ~0.4 s。改進方向：lobby 改
   epoll、減少 log、或增加 lobby thread 數。
2. **Accept 路徑**：backlog 100 + 每連線 printf，ramp 500/s 時
   connect p95 ~1.2 s；突發大量連線（開服）會排隊甚至被拒。
   建議 backlog 拉到 1024 以上。
3. **一房一 thread**：300 房 = ~305 threads，RSS 仍只有 ~12 MB，
   目前可接受；房間數再往上（1000+）thread 排程與 poll 1 s timeout
   的喚醒成本會先爆。
4. **LIST_ROOM 只回前 36 房**：payload 255 B / RoomInfoBrief 7 B，
   300 房時 client 只看得到前 36 間，找房功能在規模下失效，
   需要分頁或只回摘要。
5. **16-bit id 迴繞**：`user_id` 與 `room_id` 都是 uint16 序號，
   累計註冊超過 65536 次後 token 會碰撞（rejoin 可能進錯房）；
   長時間營運前要改寬或回收。
6. **fd limit 是部署責任**：程式沒有自己拉高 RLIMIT_NOFILE，
   上線腳本必須 `ulimit -n` ≥ 目標連線 + 餘裕。

## 結論

在 2 vCPU / 1 GB 的 agent-vm2 上（且 generator 同機搶 CPU），
5000 連線 / 2000 active / 300 房維持 90 秒零失敗、零斷線、零錯誤，
**容量達標**；主要代價是 lobby 延遲（list RTT p95 ~0.9 s）與
連線建立延遲（p95 ~1.2 s）。若要改善體驗，優先序：
backlog → lobby epoll/減 log → LIST_ROOM 分頁 → id 加寬。

## 兩台機器實測（2026-12-12）

server 在 10.0.0.126:8888（另一台 Oracle VM），generator 在
agent-vm2（10.0.0.96）以 `--host 10.0.0.126` 連入，同子網 ping
0.44 ms。注意 Oracle 映像預設 iptables 只放行 SSH，其餘 REJECT，
8888 規則必須插在 REJECT 之前（`iptables -I INPUT 1 -p tcp
--dport 8888 -j ACCEPT`），append 在 REJECT 後面不會生效。

5000 連線 / 2000 active / 300 房 / 90 s / ramp 500：

- 連線 5000 全數建立、0 失敗、0 斷線；90 s 內完成約 700 局。
- connect p50 7.2 ms、p95 83 ms（同機版 p50 92 ms / p95 1199 ms，
  分開兩台後 accept 路徑明顯改善）。
- LIST_ROOM RTT p50 91 ms（同機 391 ms）、p95 986 ms、p99 3.3 s：
  中位數大幅改善，但尾端延遲仍在，lobby thread 仍是瓶頸。
- 出現 75 個 ERROR_MSG（同機版為 0），疑似高負載下 bot 重開房間
  時的加入/出價競態；無斷線、遊戲持續完成，待進一步定位。
