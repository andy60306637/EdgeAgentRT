# 下一階段 TODO（2026/12/22 – 2027/06/30）

> 狀態：**已定案**（2026/12/20 擁有者決定）。完成一項就勾一項，並附上 commit。

## 主軸
回答一個問題：**板上自動產生的報告，能不能縮短工程師找到根因的時間？模型在報告裡有沒有額外的貢獻？**

為什麼換題目：
- 原始需求是「不用把 log 帶回來翻、不用回公司重現」，不是「1.5B 模型自己講出根因」。
- C2 的瓶頸大多在證據：12 題中有 10 題，關鍵資料（設定檔、systemd 訊息）沒被蒐集；只有 3 題是證據在手上、模型推理不到。

## 擁有者決定（2026/12/20）
- [x] 主軸：走完整路線 P0 → P1（B）→ P2（C）→ P3 C3 → P4 發布。P3 之前如果卡住，可以退回「只做 P0 求穩發布」
- [x] 模型的定位：從「判斷根因」改成「整理證據、排序、寫摘要」，不強制給根因；grounding 和 policy 照舊
- [ ] 評測者：3 月前決定（找 2–3 位同事計時，或擁有者自己盲測加上 LLM 代理當補充）；擁有者 2026/12/21：之後處理
- [x] 同意在 P0 重建映像並燒錄；燒錄前先備份板上的設定和資料
- [x] 這份 TODO 公開在 repo

## 新方向（擁有者 2026/12/21 決定）
- [x] 往「遙測編碼器」走：把系統狀態直接轉成模型 embedding 空間的向量，和文字一起餵給模型，像多模態模型讀圖片。擁有者視為專案的亮點
- [x] 排進時程（擁有者 2026/12/21 確認）：進度超前，加入新方向不影響 6 月的期限。P1 照舊；P2 改成文字事實表對照組加上 S0–S2；C3 移到 4–5 月並增加一組；6 月照常發布，遙測編碼器沒通過閘門就以文字版發布
- 問題、想法、可行性、風險和分階段 TODO：[`idea-telemetry-tokens.md`](idea-telemetry-tokens.md)

## P0 發布準備（1 月前 3 週）
- [x] 加固 root 登入與 SSH 設定（擁有者 2026/12/20 選定：第一次登入時設定 root 密碼；8f343dd）
  - 映像裡 root 是空密碼且已過期，第一次登入（console 或 SSH）一定要先設密碼；PAM 用 `nullresetok`，只在被要求改密碼時接受空密碼，設好之後空密碼一律拒絕
  - 兩個映像都一樣；dev 不再用 debug-tweaks
  - 板上用測試帳號驗證過 4 種情況；新映像上再驗證：root 第一次登入成功，測試帳號的 SSH 強制改密碼、未過期的空密碼被拒、console 強制改密碼都符合
  - 實際行為和原本寫的不同：SSH 不會問目前的密碼，直接要求新密碼；第一次登入之前，`ssh-copy-id` 這類沒有終端機的指令會失敗。`yocto/README.md` 已照實際行為修正
- [x] 重建映像，收進所有修正：host1x-fence（7c19bac）、agentd RSS（aba68b2）、上下文溢出（50116f1）（需要擁有者同意）
  - 從 f0362f7 建置（0 個警告），2026/12/21 燒錄；燒錄前的備份放在主機上，不進 repo
  - 模型和 simapp 的 TLS 金鑰從備份放回；task history、報告和基準從空的開始
- [x] 查清楚 agentd 重啟時對 simapp 報 app_anomaly 是不是誤報（546f739、190c3ee）
  - **兩層根因：**app monitor 重啟後忘了報過什麼；第一次只讀最新 15000 筆 journal，跑了兩天的 run 被看成沒有開頭（init 像是停住），run 的身分也跟著變
  - **修正：**已報過的狀態存檔（同一次開機內有效）；journal 從開機開始分批讀，讀完才判斷
  - **板上驗證：**連續重啟兩次，第二次 0 個 app_anomaly；補讀 52,776 筆約 8 秒
  - **RSS 偏差本身是真的：**同一個 simapp binary，現在 40–43 MiB，低於 12/03 學到的 49–61 MiB。擁有者同意重新學基準（2026/12/20）
  - **但原因是我們自己：**兩次 RSS 下降（約 11 MiB、5.5 MiB）的時間點，都正好是 agentd 載入模型的時候；短的 run 學不到這種情況，重新學基準也擋不住。處理方式待擁有者決定，基準在燒錄之後重新學
- [ ] 證據正確性的人工抽查（唯一還沒量測的 KPI）
  - 2026/12/24 預先登記（afccb65，`docs/experiments/2026-12-24-evidence-spot-check.md`）：現在這版的 product 32 份 + C2 24 份重播，種子固定抽 10 + 10 份，共 54 項，擁有者盲評 S/N/C/X/?，≥95% 為 S 才算通過；機械檢查 159 個引用、0 個無效 ID；抽查表在 `~/evidence-check/`，等擁有者評分
- [x] agentd 閒置 CPU 2.39%，接近 3% 上限：查原因（擁有者 2026/12/21：接受 2.18%，輪詢間隔不改，結案）
  - 2026/12/20 板上量 120 秒：cgroup 合計 2.5%。CPU 與記憶體取樣執行緒約 0.7%（多半是 system time）、app monitor 約 0.7%（每 5 秒對整個 run 跑一次 logbase check）、子行程（每 2 秒的 systemctl、每 5 秒的 journalctl）約 1.0%
  - 取樣執行緒每秒讀所有行程的 stat，卻只用到整體 CPU 和 MemAvailable；改成不讀之後降到 0.05%，合計 2.18%
  - 剩下的：app monitor 約 1.0%（主要是每次重新正規化 3000 行）；`systemctl show` 每次 8.9 ms、每 2 秒一次，約 0.45%；`journalctl` 每次 9.6 ms、每 5 秒一次，約 0.19%
- [x] 計畫書勾選 T10、T14（2026/12/20）
- [x] 連線證據只留本次 run 的 findings（546f739；C2 重播：規則答案 24/24 不變、模型答案 23/24 相同）：規則端已經依 run 開始時間過濾（`core/investigate/src/assess.cpp`），但給模型的證據沒有過濾，C2 的報告中幾乎都是前幾題留下的 findings（見下方「參考資料帶來的檢查」）
- [x] **完成標準：** 新映像燒錄後，E3 冒煙測試和 product 32/32 都通過（2026/12/21，`docs/experiments/2026-12-21-p0-reflash-check.md`）
  - 第一次跑 29/32：3 題「什麼都沒壞」都怪到相機服務 nvargus-daemon。原因是放回 TLS 檔時群組設錯，simapp 開了相機之後失敗兩次，相機服務每次多留約 27 MiB，漲到 212 MiB，越過記憶體大戶候選的固定門檻 200 MiB（E1 時是 152 MiB）
  - 重啟相機服務後重跑 32/32（程式沒有改）；E3 冒煙 R、D0 各 2/2
- [x] 記憶體大戶候選用固定 200 MiB 門檻，結果會受環境影響（相機 app 一直重啟、真實產品本身就超過 200 MiB）
  - 擁有者 2026/12/21 原本選 a（有記憶體壓力的證據才列入）。實作前發現：F11 的 3 題 mem_hog，demo-hog 佔 387–659 MiB，但 MemAvailable 還有 557–831 MiB（15–23%）、PSI 是 0；這 3 題和「什麼都沒壞」的 3 題事件內容完全一樣，標準答案本身就假設「大就是元兇」。照 a 做會變 29/32
  - 擁有者改選 b：和行程自己平常的大小比。`edgeagent-ctl baseline learn-memory` 在系統正常時學每個行程名稱平常的 RSS；`get_process_stats` 在證據裡附上 `usual_rss_kb`；原本用「最大 RSS」的 6 個地方（候選清單、grounding、記憶體規則、沒有規則時的備案、報告句子、復原前的再確認）都改用「比平常多多少」，門檻不變。沒學過的行程從 0 算起，所以新出現的大行程仍是嫌疑；沒有基準檔或舊的 trace，結果和以前完全一樣
  - 板上驗證（2026/12/21，`docs/experiments/2026-12-21-g-h-usual-sizes.md`）：nvargus-daemon 在 207.7 MiB 時，映像裡的 agentd 3 題「什麼都沒壞」0/3（都怪 nvargus），新的 3/3；product 32/32；C2 規則重播 24/24 不變
- [x] simapp 重新學基準（擁有者已同意）
  - G 的處理（擁有者 2026/12/21 選 A）：apps.d 新增 `high_only`，simapp 設 `high_only = rss_kib`，RSS 低於範圍不算偏差，高於範圍照報；其他數值（例如 fps）不受影響
  - 2026/12/21 重學：4 個正常 run（設錯 TLS 群組的 4 個失敗 run 跳過），app monitor 回到 watching；在兩天 run 的實際資料上，`high_only` 讓 13,026 行的 rss_kib 偏差消失；板上載入模型時沒有誤報
- [ ] 觀察 nvargus-daemon 的大小：重開後 153.6 MiB，幾次相機 session 後到 196–208 MiB，再重啟 simapp 三次沒有繼續長（2026/12/21）；平常大小是開機 23 小時後學的 169.4 MiB

## P1 補證據缺口，方向 B（1 月 – 2 月中）
- [ ] agentd 讀 apps.d 宣告的 app 設定檔（唯讀、遮蔽敏感值）
- [ ] 把 systemd 自己的訊息（notify 被拒、start limit、依賴失敗）對應到該 unit
- [ ] 依〈Writing effective tools〉設計成一個彙總型工具（暫名 `get_unit_config`），不做讓模型自己翻的 `read_file`：一次回傳 unit 加 drop-in 的有效設定、和上次正常啟動的差異、systemd 對該 unit 的訊息；預設精簡輸出，截斷時提示怎麼縮小範圍
- [ ] 用 C2 的 12 題當開發集（照實揭露已看過），量證據覆蓋率，從 2/12 往上提高
- [ ] **注意：** 這是開發數字，不當成結論

## P2 改變模型的角色，方向 C（2 月中 – 3 月）
- [ ] 報告格式改成「時間軸 + 可疑點 + 建議下一步」
- [ ] 模型只負責整理和排序，不強制給根因；grounding 照舊
- [ ] 試加 2–3 個多樣、典型的「證據 → 結論」few-shot 範例（〈Effective context engineering〉）。目前最大 prompt 1,923 token，4K 內約有 2K 空間；先在 C2 的 H01、H04、H06 上看有沒有改善（開發數字）
- [ ] **完成標準：** 單元測試加上 C2 重播，確認不溢出、不引用不存在的證據
- [ ] 遙測編碼器：文字事實表對照組 + S0–S2（擁有者 2026/12/21 排進 P2；細節與閘門在 `idea-telemetry-tokens.md`）

## P3 C3 實驗（4 月 – 5 月；2026/12/21 由 3 – 4 月延後）
- [ ] 新的 held-out 故障，由獨立的一方撰寫並封存
- [ ] 三組比較：原始 log、只有規則的報告、報告加模型摘要
- [ ] 量測：工程師找到根因的時間、正確率、信心十足但錯誤的報告數
- [ ] 預先登記，執行前 commit
- [ ] 每題先確認「解得出來」：板上蒐集得到的資料足以讓人找到根因，才收進題庫（〈Demystifying evals〉：0% 通過率最常是任務壞了）
- [ ] 試驗隔離：每題之間清掉上一題留下的狀態（連線 ring、history、app log 監看），或在證據裡只留本題時窗；在預先登記裡寫明
- [ ] LLM 代理評測者：用 C2 擁有者的 56 筆盲評分數校正一致性；給「不知道」選項，每個面向一個 judge。校正夠好才當次要指標
- [ ] 用 capability / regression 的框架寫結果：E2、C1、product 32/32 是 regression suite，C2、C3 是 capability eval
- [ ] 決策規則草案：
  - **報告有用：** 只有規則的報告相對於原始 log，時間中位數至少減少 30%，正確率不降
  - **模型加分：** 報告加模型摘要相對於只有規則的報告，時間再減少，而且信心十足但錯誤的報告不增加
- [ ] **風險，誰來計時：**
  - 同一位評測者不能用不同組別看同一題；只有一位評測者時，結果只能當作個案
  - 擁有者當評測者的話，不能看 C3 故障，審核要改由另一個獨立 agent 做
  - 最好找 2–3 位同事，每人約 1 小時
  - 用大模型扮演工程師當次要指標，不能取代真人

## P4 發布（6 月）
- [ ] 更新文件和 benchmark 報告
- [ ] 影片（擁有者）
- [ ] 發布（擁有者）
- [ ] 挑戰與解法紀錄定稿：把「模型的價值」移到已解決，或寫成有證據支持的取捨

## 參考資料帶來的檢查（2026/12/20）
- **history 會不會在試驗之間洩漏：不會。**
  - C2 執行時 history 的 drop-in 不在板上，24 份報告都沒有 history 段落。
  - 就算開著，history 也是在任務結束後才加進報告，規則和模型都看不到（`docs/design/history-store.md`）。
- **另一個跨試驗的管道：連線時間軸會殘留。**
  - 抓包 ring 以開機為單位，C2 所有題目都在同一次開機內跑。
  - 規則端會丟掉本次 run 開始之前的 findings；給模型的證據卻沒有過濾。
  - C2 有連線證據的報告中，findings 幾乎全部早於本題 app 開始執行的時間（每份 80–171 筆）。
  - **影響：**這是雜訊，不是答案外洩，不會灌高分數；反而可能誤導模型，也是 8/24 上下文溢出的來源。在現場，同一次開機內較早的事件也會造成同樣的問題，所以這是產品 bug，修正列在 P0。
- **參考資料：**
  - [Effective harnesses for long-running agents](https://www.anthropic.com/research/effective-harnesses-for-long-running-agents)
  - [Effective context engineering for AI agents](https://www.anthropic.com/research/effective-context-engineering-for-ai-agents)
  - [Writing effective tools for AI agents](https://www.anthropic.com/research/writing-tools-for-agents)
  - [Demystifying evals for AI agents](https://www.anthropic.com/research/demystifying-evals-for-ai-agents)

## 延伸題（P3 結果出來再決定）
- [ ] T13：換推論引擎，評估能不能放進更大的模型
- [ ] D：往真實產品走（有隱私和授權的限制）
- [ ] T12：MCP、UI、RAG；T08 的知識庫
