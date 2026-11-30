# 黃金泳灘巴士班次

ES3C28P（ESP32-S3 + 2.8 吋 240×320 ILI9341）直身顯示「黃金泳灘」下一班同再下一班到站時間，每 45 秒更新。

畫面上有六條線：

| 路線 | 公司 | 方向 |
| --- | --- | --- |
| 52X | 九巴 | 往旺角 |
| 61M | 九巴 | 往荔景 |
| 53 | 九巴 | 往荃灣 |
| K51 | 港鐵巴士 | 往富泰 |
| K53 | 港鐵巴士 | 往屯門站（西鐵站） |
| K51A | 港鐵巴士 | 往富泰 |

紅色牌是九巴，藍色牌是港鐵巴士。下兩班用 `HH:MM`。五分鐘內到站嘅第一個時間會用橙色。WiFi 斷線會自己再連，右上角保留最後成功更新嘅時間。

## 改 WiFi

打開 `src/main.cpp`，最上面兩行已經係：

```cpp
static const char* WIFI_SSID = "YOUR_WIFI_SSID";
static const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
```

如果改返 `YOUR_WIFI_SSID`，螢幕會提示設定網絡，唔會亂連。

## 編譯同燒錄

要裝 [PlatformIO](https://platformio.org/)。

```bash
pio run
pio run -t upload
pio device monitor
```

板子係 `esp32-s3-devkitc-1`，但目標硬件係 ES3C28P：16MB flash、8MB OPI PSRAM。`platformio.ini` 已經按呢個規格覆寫。用 USB-C 燒錄。如果上傳連唔上，按住 BOOT，撳一下 RESET，再放 BOOT。

Serial 速度 115200。成功之後會見到每條線揀中嘅車站同兩個時間。

## 車站點解咁揀

2026-11-07 用九巴同港鐵即時 API 對過：

- `813A44129E51981F`（黃金泳灘 TM221）係對面線，52X 去屯門市中心、61M 去屯門、53 去元朗。
- `F9D89A6B45DFD0A0` 而家唔係呢三條線嘅站。
- 往旺角、荔景、荃灣嘅站係 **黃金泳灘 (TM312)**：`971554761E4413EF`。當刻 ETA 分別係旺角（柏景灣）、荔景（北）、荃灣（如心廣場）。

程式每次都再核對目的地。如果呢個站號失效，會再試上面兩個後備站，以及 service type 1 至 3。

港鐵 `getSchedule` 回應冇站名，所以用數據字典入面「黃金泳灘」嘅站號，並用方向對過當晚上線資料：

- K51 往富泰：`K51-D100`（`lineRef` 係 `K51_TL_FT`）
- K53 往屯門站：`K53-D060`（循環線返屯門嗰邊，唔係去掃管笏嘅 `K53-U100`）
- K51A 往富泰：`K51A-D080`（當晚 API 話暫時冇到站時間，站號來自港鐵站表）

如果回應日後有「黃金泳灘」字樣，會優先用名字對到、而且係回程（站號帶 `-D`）嗰個站。

## 畫面同字

直向係 `setRotation(0)`，240×320。路線編號同時間用 TFT_eSPI 內建字（font 2、font 4）。內建字冇中文，所以標題同目的地用一份嵌喺韌體入面嘅 16×18 點陣，只包含畫面上用到嘅字，來源係 WenQuanYi Micro Hei（Apache 2.0）。

改咗 `src/main.cpp` 入面嘅中文之後，重新產生字型：

```bash
python3 scripts/gen_cjk_font.py
```

## 顏色唔啱

`include/User_Setup.h` 按 LCDWIKI 嘅 ES3C28P 設定：BGR 同畫面反相。如果成塊顏色相反，註釋 `TFT_INVERSION_ON`。如果紅藍對調，註釋 `TFT_RGB_ORDER`。畫面撕裂先至把 `SPI_FREQUENCY` 降到 `27000000`。

背光係 GPIO45，高電平點亮。LCD reset 同 ESP32-S3 嘅 EN 共用，所以 `TFT_RST` 係 `-1`。

## 更新同斷線

連上 WiFi 之後先對時（香港時間，UTC+8）。九巴時間直接來自 ETA 字串；港鐵俾嘅係幾多秒後到，再用時鐘換成 `HH:MM`。對時未完成時，會用九巴回應入面嘅時間做後備。

每 45 秒由頭拉一次。某條線失敗會保留上次成功嘅時間，右上角變成「失敗」。WiFi 斷開會顯示「斷線」，大約每 10 秒再連，連返會即刻更新。
