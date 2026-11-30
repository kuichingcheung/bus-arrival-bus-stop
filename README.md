# 巴士班次實時顯示

ES3C28P（ESP32-S3 + 2.8 吋 240×320 ILI9341）直身顯示下一班同再下一班到站時間，每 45 秒更新。

畫面上有六條線（呢個係我睇嘅巴士站，需要改返做你自己需要嘅巴士路線同方向）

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


## 更新同斷線

連上 WiFi 之後先對時（香港時間，UTC+8）。九巴時間直接來自 ETA 字串；港鐵俾嘅係幾多秒後到，再用時鐘換成 `HH:MM`。對時未完成時，會用九巴回應入面嘅時間做後備。

每 45 秒由頭拉一次。某條線失敗會保留上次成功嘅時間，右上角變成「失敗」。WiFi 斷開會顯示「斷線」，大約每 10 秒再連，連返會即刻更新。
