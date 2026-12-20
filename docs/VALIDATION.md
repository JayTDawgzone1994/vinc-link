# VINC Link v0.2-r2 主機驗收 · 2026-12-20

線路版本 `02`。使用 [共同驗收規格](ACCEPTANCE.md) 與 [建置步驟](USAGE.md)。測試組合為本次 Link 原始碼與 Open-VINC `0fb42f277c5d621c7c01d69f6c6609d4a366c1db` 加上相應的 Ribosome 變更。驗收使用合成觀測，未接實板。

## 結果

同一部 Ryzen 7 5700X3D，x86-64，Ninja Release。Linux 在 WSL2 上執行。先建置並安裝乾淨的 Open-VINC SDK，再建置 Link。

| 項目 | Windows 11 build 26300 | Ubuntu 24.04 WSL2 |
| --- | --- | --- |
| 編譯器、標準庫 | MSVC 19.51.36257、MSVC STL 145、Windows SDK 10.0.26100 | GCC / libstdc++ 13.3.0、glibc 2.39 |
| CMake、Ninja、Python | 4.3.2、1.13.2、3.13.12 | 3.28.3、1.11.1、3.12.3 |
| 核心、生成、桌機、傳輸整合 | 11/11 | 12/12，多一項 PTY 中繼 |
| 獨立核心 | Release 4/4 | Debug ASan + UBSan 4/4 |
| 安裝後獨立 C++17 範例 | 1/1 | 1/1 |
| 搬移 App 後本機與 Link 換源 | 兩者通過 | 兩者通過，另重跑 link.desktop 3/3 |

可用下列命令重做 Linux 核心檢查。測試包含故意損壞的輸入。

```sh
cmake -S . -B build/san -G Ninja -DCMAKE_BUILD_TYPE=Debug "-DCMAKE_CXX_FLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie" -DCMAKE_EXE_LINKER_FLAGS=-no-pie
cmake --build build/san
ctest --test-dir build/san --output-on-failure
ctest --test-dir build/full -R '^link.desktop$' --repeat until-fail:3 --output-on-failure
```

## 證據與邊界

- **固定輸入**　兩份 JSON 保持原貌。SHA-256 分別為 `727cd151e6d586ae65c6a344017ef55e349d3928f5cbbfc414ae8b92f210902d`（v0.2）及 `0e46400f0da03ef51ae85eda8dc27858e1abc0c43242b788bccd63c1b9930d50`（復原 r1）。`link.wire` 核對 58 + 29 幀、9 組分幀、60 個切點、30 個欄位錯誤。
- **雙端狀態**　`link.injection` 完成 T01–T24 共 116 步。`link.recovery` 讓 H、D 自行產生輸出，20 案 185 步逐幀符合基準。`link.generic` 包含六組分段、G1–G13 的主機觀察點和非法組態。覆蓋服務重建、時鐘倒退、號碼耗盡、心跳與控制工作受阻、短寫、重連和公平性。G10 使用模擬窄時鐘，G11/G13 驗證同步寫入及轉接器持有副本的時序，包括 49/50/51/52 ms 的邊界。未驗實板 DMA。
- **生成 M1/M2**　`link.codec.cpp17`、`link.codec.cpp23` 與 `link.codec.cross` 驗 13 筆正文（7 筆往返、6 筆拒收）、836 個截斷長度、尾端資料、128/129 筆邊界與原值保留。Windows 與 Linux 產生的四份標頭逐 byte 相同。另在兩個 OS 間互讀 836-byte 巢狀正文，兩個方向均符合 `6b2e2004914a5a5bb1fd76cfcbb6c69abd1bbf2495f73af86bc4cbec6c922197`。Ribosome 專項紀錄在 Open-VINC 的 `src/vinc/ribosome/LINK_VALIDATION.md`。
- **桌機 M4/M5**　`link.desktop` 用真實多程序 Context 與記憶體雙端串流。無過載組 A、B、C 各一次。唯一讀者保留原訂閱。失效完成撤下並同步後取得 `NoPublishedData`，同 boot 重連必須等下一筆觀測，改 boot 後重新開始。另一個 UID 的振動狀態繼續交付。另驗重訂、同名來源衝突、33 個讀者跨頁查詢成功、查詢逾時維持需求。兩槽慢讀者組報告 `lost=7 events=1`。尚未精準注入第二頁逾時。
- **G8**　先撤權的舊候選不能提交，先提交的結果可稍後派送。在途提交與撤權同時發生時，映射保留待退場狀態到提交結果確定。以本機發布結果與世代核對順序。
- **讀者相同**　各平台兩次部署內的讀者 SHA-256 相同。Windows 為 `df8e95fcae4322c6642ec4971ac7b8ff08bb12ed6768af4e0e3aa4bbbd1ddb9c`，Linux 為 `879dd2fd611169f3eeb5666da5fb4efae5478e5dbad5b710762819493aed7696`。這些值識別當次二進位檔，不要求重建後的檔案逐 byte 相同。

## 資源和短時量測

兩個 64 位環境的 `sizeof` 為 Endpoint 3,536、每個 Route 1,192、Frame 1,020、Decoder 1,048 bytes。Endpoint 內已有編解碼狀態，不要再把四項直接相加。兩條路由的端點與路由陣列合計 5,920 bytes，未含應用、傳輸與堆疊。`link.wire` 及 `link.generic` 的配置觀察未見 new/new[]。Linux 靜態庫未見 C++ 配置與例外符號。獨立範例執行檔 Windows 為 34,304、Linux 為 38,984 bytes。桌機檔案大小不能推算 MCU Flash。

`link.transport` 是單程序雙端 TCP loopback。兩次 session、每次兩流、各流 64 筆，正文 12 bytes，每筆線路資料 59 bytes。H、D 輸出預算各 11、13 bytes。每組送達 256 筆，送出前刻意覆蓋 32 筆，過齡淘汰、拒收與傳輸缺號均為 0。量測從呼叫端取樣到接收端交付，未串接桌機 Bus。Linux 額外使用 Python 在兩條 TCP 串流之間橋接 raw PTY。這只驗證串流，未使用實體串列驅動。

| 路徑 | 有效量測 ms | 筆/s | 雙向 B/s | p50 / p99 µs | 首開 / 重連 / 最大關閉 µs | CPU | 程序峰值 bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Windows TCP | 32.218 | 7,946.0 | 468,813.5 | 174.9 / 475.5 | 3,803.4 / 2,282.4 / 148.0 | 56.86% | 7,507,968 |
| WSL TCP | 11.427 | 22,402.3 | 1,321,737.9 | 78.0 / 149.9 | 600.4 / 390.5 / 43.5 | 90.52% | 12,574,720 |
| WSL TCP–PTY–TCP | 71.615 | 3,574.7 | 210,906.5 | 387.4 / 1,050.3 | 5,407.7 / 2,803.0 / 345.2 | 28.74% | 12,718,080 |

CPU 為測試程序的 CPU 時間除以程序牆鐘時間，含啟停，不含 Python 中繼。TCP 空閒組 Windows 2.215 s、0.70%，WSL 2.202 s、0.94%。短測排程波動很大，WSL PTY 另一次 p99 曾到 18,162.7 µs，Windows 部分空閒樣本低於 CPU 計時解析度。這些數字用於重現及量級判讀，不能當作吞吐上限、平台排名或硬即時承諾。

## 初次失敗與重測

- Windows 沙箱中 MSVC 在 CMake 編譯器探測時回報 C1902。在正常的 MSVC 開發環境重做乾淨建置後通過。一次 Web UI 的 31411 綁定失敗，未變更預設埠，復測成功。
- WSL 初次建置找不到已安裝的 Node。補入該機 Node 24.22.2 的 PATH 後，隔離來源副本又因遺失上游 Git 資訊而失敗。補齊原有固定版本資訊，在副本內完成離線 npm 安裝，再建置 SDK 通過。
- R2b 的測試器在 5,000 ms 漏掉心跳，R4b 在 250 ms 漏掉到期工作。G1 初始時間差一毫秒，G12 曾把時鐘從 200 推回 159。更正測試器的事件順序，保留原始向量與期限。
- 審查後補測同 boot 服務重建、寫入第一個 byte 後的 200 ms 期限、取樣時間與撤權世代。特別涵蓋控制工作已等 749 ms 才短寫，以及逾時同刻收到新握手的情境。以修正後的完整套件計入上表。

剩餘驗證集中於 [TODO](../TODO.md)。
