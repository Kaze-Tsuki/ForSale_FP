# For Sale 測試流程

前提：Debug / Release 已 build，`test_data` 通過。
啟動：1 個 server + 2 個 TUI client + 1 個 CLI client
（各自獨立 config）。

```bash
./build/src/server/server_app 8888
./build/src/client/client_tui 127.0.0.1 8888 alice.conf
./build/src/client/client_tui 127.0.0.1 8888 bob.conf
./build/src/client/client_app 127.0.0.1 8888 carol.conf
```

## 1. Basic server/client function test

### Lobby

- list：refresh rooms / `list [page]`，分頁正確
- setting：Room Settings 編輯 profile、切換 setting 編號
- name：設定玩家名稱，config 重新啟動後保留
- create public room → 出現在 list
- create private room（設密碼）→ 不出現在 list
- join public room → 進到 prepare
- join private room：無密碼/錯密碼被拒，
  Join by Room ID + 正確密碼 → 進到 prepare
- join 不存在/已滿房間 → 被拒，留在 lobby
- 非法 room setting 建房 → 被拒

### Prepare（等待室）

- chat：房內互通，lobby 收不到
- ready：人數顯示正確，未全員 ready 不開局
- 人數達 min_users 且全員 ready → 開局
- leave → 回 lobby，再加入
- room setting 顯示與建房設定一致
  （min/max users、rounds、money、bid_diff）

### Phase 1（買房產）

- 翻牌數 = 玩家數 + bid_diff
- bid：合法出價、<= 最高價被拒、> 自己現金被拒
- pass：拿最低牌付半價；牌不夠時空手 pass 不付錢
- 非自己回合行動 → 被拒
- 回合結束：贏家拿最高牌付全額，現金/持有牌正確
- chat 正常

### Phase 2（賣房產）

- 支票數 = 持有房產人數
- sell：賣自己的牌、賣別人的牌被拒、重複提交被擋
- pass：不拿支票，最低支票無人領
- 結算：依牌大小分支票，金額正確

### End / 異常

- 排名 = 剩餘現金 + 支票，全員回 lobby，可再開局
- timeout 30 秒 → server auto-pass / auto-play
- 斷線 → rejoin 回座位；錯 token 被拒
- 開局後 join → 被拒

## 2. Advanced stress test

- Release build 啟動 server（確認 fd limit、backlog、防火牆）
- 跑全壓：5000 連線 / 2000 active / 300 房 / 90 秒

```bash
ulimit -n 65536
./build-rel/src/test/stress_test --host <server-ip> --port 8888 \
  --connections 5000 --active 2000 --rooms 300 \
  --duration 90 --ramp 500 --rounds 7
```

- 壓測中開真人 client 觀察：
  - refresh rooms / list 分頁
  - 建 public / private room、密碼加入
  - 正常開局打完一局（rounds=1 即可）
- 判讀：0 連線失敗、0 斷線；generator CPU/RAM 未飽和；
  list RTT 與 `src/test/README-stress.md` 基準對照；
  少量 stale bid/sell errors 屬過載遲到，join 錯誤/
  大量斷線/list 無回覆為失敗
- 壓測後：新連線正常、fd 數回基準、log 無 error 洪水
