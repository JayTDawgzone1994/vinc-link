# VINC Link

讓桌機上的 Open-VINC Module 用原來的 Topic 和訊息型別讀取嵌入式裝置的最新狀態。從本機模擬器換到裝置時，部署端調整映射，訂閱模組可以沿用同一份執行檔。

**v0.2-r2 已凍結。** C++17 核心可獨立使用。選配的 C++23 桌機程式庫把裝置狀態接到 Open-VINC。已用 Windows、WSL 的合成裝置驗證，實板與 macOS 仍待驗。

```text
裝置來源 → 應用轉接 → Link Core (D) ═══ 有序雙向串流 ═══ Link Core (H) → Bridge → 本機 Topic
```

線路版本 `02` 只讓裝置送出核准的狀態。管理與心跳雙向傳遞。壓力下可以略過中間值，斷線後必須等新取樣才能恢復。需要逐筆交付的事件、控制指令與參數寫入不在本版範圍。

| 要了解的內容 | 入口 |
| --- | --- |
| 角色、封包、狀態轉移、期限與資源所有權 | [v0.2-r2 最終交付契約](docs/VINC-Link-v0.2-r2.md) |
| 重現原始案例、復原案例及新增的 G1–G13 | [共同驗收規格](docs/ACCEPTANCE.md) |
| 不改動既有封包的兩份測試資料 | [基準向量](docs/vectors/VINC-Link-Vectors-v0.2.json) · [復原向量](docs/vectors/VINC-Link-Recovery-v0.2-r1.json) |
| 建置、使用端範例及 I/O 接線 | [使用說明](docs/USAGE.md) · [獨立雙端範例](examples/standalone/main.cpp) |
| Micro-VINC 接入與板端驗收 | [交接說明](docs/PLAN.md) |
| 版本、實測結果與限制 | [主機驗收紀錄](docs/VALIDATION.md) · [待驗工作](TODO.md) |

Open-VINC 端維護同一份桌機與裝置協定核心。Micro-VINC 端維護本地發布訂閱、板級 I/O 和應用轉接。兩邊可以先在沒有實體裝置的環境獨立驗證。

## 先跑獨立核心

需要 CMake 3.20 以上與 C++17 編譯器。主機測試另需 Python 3.11 以上，關閉測試時核心無此依賴。

```sh
cmake -S . -B build/core -DCMAKE_BUILD_TYPE=Release
cmake --build build/core --config Release
ctest --test-dir build/core -C Release --output-on-failure
```

韌體用 `-DBUILD_TESTING=OFF`，連結 `vinc_link::core`。桌機完整測試另需具有 `--link-codec` 的 Open-VINC SDK，詳見[建置步驟](docs/USAGE.md#full)。安裝 Link 不會自動啟動服務或占用任何連接埠。

程式碼依 [Apache License 2.0](LICENSE) 授權，散布時請一併保留 [NOTICE](NOTICE)。
