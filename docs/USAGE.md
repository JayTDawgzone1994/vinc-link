# VINC Link 使用說明

## 獨立 C++17 核心

先在 [範例](../examples/standalone/main.cpp) 觀察一個開關從取樣到交付與斷線撤回的完整流程。它只連結 `vinc_link::core`，C++17 消費端不需要桌機 SDK、Python 或板級函式庫。以下在儲存庫根目錄執行，使用 Ninja 單組態。

```sh
cmake -S . -B build/core -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build/core
cmake --install build/core --prefix "<absolute-link-prefix>"
cmake -S examples/standalone -B build/consumer -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=<absolute-link-prefix>"
cmake --build build/consumer
ctest --test-dir build/consumer --output-on-failure
```

韌體也可以用 `add_subdirectory`。核心只編譯 [四個來源檔](../src/CMakeLists.txt)。若在主機上跑測試，省略 `-DBUILD_TESTING=OFF` 即可使用 CTest。

### 如何推進一條連線

- **生命週期**　每條串流由一個執行者序列化操作 [Endpoint](../include/vinc/link/endpoint.hpp)。呼叫端保存 `Route` 陣列、Topic 字串、回呼環境和裝置的 `last_offer`。這些物件須活得比端點久。首次用零值狀態。服務重建需沿用歷史下限，裝置在同一次 boot 內分配嚴格遞增且不重用的 Publisher ID。改變路由配置需先停用相關端點。
- **路由**　`RouteConfig` 固定 Topic、schema、最大正文、首筆期限、過期門檻、送出前年齡上限、驗證函式及是否檢查取樣時間。三個期限用毫秒。驗證函式需完整解碼，並在有時間欄位時回填其值。H 透過 `demand` 表達需求與授權。D 以 `allow` 管理授權。
- **推進**　使用不倒退的 64 位毫秒時間呼叫 `advance(now_ms, data, size, writer, budget)`。無資料時也要推進心跳與期限。先推進到事件時間，再依實際先後處理外部事件。依 `consumed` 保存未用輸入，依 `written` 記錄已交付輸出。`Budget` 分別約束輸入 bytes、輸出 bytes 與輸入幀數。遇到零進度時等待 I/O 或到期再處理，不用 `pending` 驅動無限空轉。
- **取樣**　D 在取得輸入當下呼叫 `acquire(index, now_ms)`。估測完成後交給 `complete(ticket, bytes, size)`。只有符合當前流與世代的完整觀測能進入待送槽，舊票據不得重送。失效用 `invalidate`，換源用 `replace_source`。H 的 `deliver` 同步借用正文，需留存時先複製。`withdraw` 立即撤回有效性。
- **寫入**　`Writer::write` 同步回傳已承接的前綴長度，範圍為 0 到本次提供的長度。回傳後一律不保留指標。首 byte 被承接時固定該幀。DMA 轉接需自行擁有傳送緩衝及處理取消。不得重入端點。
- **診斷與停止**　檢查 `Progress.fault`、`wire`、`diagnostic()` 與各路由的 `counters`。拒收、持續等待和整線重建的條件見[契約](VINC-Link-v0.2-r2.md#lifetime)。停止時先 `disconnect()`，再釋放外部資源。不要把不同觀測位置的損失相加。

<a id="full"></a>

## 主機生成與完整桌機測試

需相同工具鏈建置的 Open-VINC SDK、C++23、Python 3.11 以上，及 Open-VINC 自身的建置依賴。先用包含 `ribosome --link-codec` 的來源安裝 SDK。舊版生成器無法產生這些 header。以絕對路徑替換括號內的目錄。

```sh
cmake -S ../open-vinc/src -B build/framework -G Ninja -DCMAKE_BUILD_TYPE=Release -DVINC_BUILD_APPS=OFF -DBUILD_TESTING=OFF -DVINC_INSTALL_SDK=ON "-DCMAKE_INSTALL_PREFIX=<absolute-sdk>"
cmake --build build/framework
cmake --install build/framework
cmake -S . -B build/full -G Ninja -DCMAKE_BUILD_TYPE=Release -DVINC_LINK_GENERATE=ON -DVINC_LINK_DESKTOP=ON "-Dvinc_DIR=<absolute-sdk>/lib/cmake/vinc"
cmake --build build/full
ctest --test-dir build/full -V
cmake --install build/full --component Unspecified --prefix "<absolute-link-prefix>"
cmake --install build/full --component VincApp_LinkDesktopProbe --prefix "<absolute-probe-prefix>"
```

`LinkDesktopProbe` 是驗收 App，只在測試建置中提供。移至另一目錄後，從儲存庫根目錄執行對應平台的指令。

```sh
python desktop/tests/verify.py "<absolute-probe-prefix>/LinkDesktopProbe/LinkDesktopProbe.exe" link_reader.dll
python3 desktop/tests/verify.py "<absolute-probe-prefix>/LinkDesktopProbe/LinkDesktopProbe" liblink_reader.so
```

第一行對應 Windows，第二行對應 Linux。開發中的 App 先 `find_package(vinc CONFIG REQUIRED)`，再 `find_package(vinc_link 0.2.0 EXACT CONFIG REQUIRED)`。Bridge 連結 `vinc_link::desktop`，使用 OSAL Socket 另連結 `vinc_link::transport`。

### 生成自己的正文

`VINC_LINK_GENERATE` 建置驗收用的 [型別](../generation/messages/GimbalState.msg) 和[欄位上限](../generation/fixtures.limits)。單獨開啟時預設讀取相鄰的 Open-VINC 原始碼，也可設定 `VINC_LINK_OPEN_VINC_SOURCE`。交叉編譯時用 `VINC_LINK_RIBOSOME` 指向能在建置主機上執行的生成器，並提供 `VINC_LINK_BUILTINS` 目錄。

```sh
ribosome --input "<messages>" --output "<dedicated-output>/vinc_link_wire" --link-codec "<profile.limits>"
```

輸出使用獨立目錄。兩端應核對 `Receiver::manifest.accepts(Sender::manifest)`。例如 `vinc_link::wire::GimbalState` 提供 `Value`、`schema`、`max_body`、`encode` 和 `decode`。以 [測試](../generation/tests/codec.cpp) 示範的方式檢查回傳狀態。裝置只需要輸出 header。改實際欄位或上限時重新生成，勿直接傳送 C++ 物件的記憶體。

### 桌機接線

參考 [Mapping 與 Bridge](../desktop/include/vinc/link/bridge.hpp)、[雙裝置驗收 Module](../desktop/tests/source.cpp) 和[串流轉接](../transport/include/vinc/link/socket_transport.hpp)。

1. 為每個裝置路由提供 `Mapping<Message>`，指定 UID、路由索引、本機 Topic 及正文轉換。使用 Eager Publisher。把所有映射的穩定指標交給同一個 `Deployment`，每台裝置一個 `Bridge`。來源或目的地衝突要看 `status().blocked`。授權預設關閉，確認配置後才 `authorize(true)`。
2. Link 執行者持續推進 Bridge。有已連線的可信 OSAL 串流時，可移交給 `SocketTransport<Bridge>`。用 `random_session()` 接上 HostConfig 的隨機來源並處理失敗。檢查 `advance` 的 Result、`closed`、`buffered` 及 Link 診斷。重連需建立新串流與轉接器。
3. 每個映射由單一 Bus 執行者定期呼叫 `service(context, get_mid(), deadline)`。未建立 Publisher 時也要查讀者。查詢使用有界的絕對期限。不要讓 Bus 等待卡住 Link 執行者。先前已取得提交資格時撤權會回 `PendingCommit`，應等該筆有結果、`retiring` 清除才視為切換完成。
4. 停機時撤權，停止傳輸並讓連線執行者退出，待 Bus 執行者完成在途工作後呼叫映射的 `close()`。檢查關閉結果，再釋放 Context 與路由儲存。
