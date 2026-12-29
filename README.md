# QX-StopWatch

手首の M5Stack StopWatch を、Sony QX シリーズの**背面液晶**（ファインダー）代わりにする。

![DSC-QX100 の背面に取り付けた M5Stack StopWatch。丸い画面にライブビューと設定メニューが表示されている](docs/qx-stopwatch.jpg)

## 誰のためか
Sony QX シリーズを、スマホなしで使いたい人。
写真のように M5Stack StopWatch を QX の背面に取り付けても、QX を好きな位置に置いて手元で使ってもよい。背面液晶代わりの画面で、映像を見ながらピントや露出を合わせる。撮影は QX 本体のシャッターボタンで行う。

> **動作確認は DSC-QX100 のみ**です。QX シリーズは Camera Remote API が共通のため QX10 / QX30 / QX1 などでも動く可能性がありますが、作者は未検証です（自己責任でお試しください）。

## 構成
| | |
| --- | --- |
| カメラ | Sony QX シリーズ（Wi-Fi のアクセスポイントになる。Camera Remote API = HTTP の JSON-RPC）。**検証機は DSC-QX100** |
| 手元 | M5Stack StopWatch（ESP32-S3R8、1.75 インチ円形 AMOLED 466×466、タッチ、ボタン 2 つ＋電源ボタン、振動） |
| 開発 | Mac（まず Mac からカメラの通信を確かめる） |

StopWatch と QX だけで完結させる（スマホやパソコンは要らない）。

## できること
- ライブビュー表示（約 13〜15 fps）
- タップでピント合わせ（結果を振動で通知）
- タッチ撮影（タップでピントを合わせてそのままシャッター。既定 OFF、上下フリックで ON/OFF。状態は画面上段中央に表示）
- 左右フリックで露出補正
- 撮影情報の HUD（焦点距離＋W–T ズーム目盛り／StopWatch の電池／撮影モード・SS・F値・露出補正・WB）
- タイル型メニュー（撮影モード・F値・ISO感度・露出補正・ホワイトバランス・セルフタイマー）
- メニュー中央の「ボタン入替」で、メニューを開くボタンを青↔黄で入れ替え
- 全画角／丸窓表示の切り替え（赤ボタン）
- 撮影するとライブ枠が一瞬光る（撮影フィードバック）
- 焼き付き対策（無操作で減光、静止表示の微移動）
- 設定（タッチ撮影・ボタン入替）を本体に保存（NVS。再起動後も維持）

## これから
- 動画の録画開始／停止（`startMovieRec` / `stopMovieRec`）

## 使い方（ライブビュー）
1. Wi-Fi の設定: `firmware/include/wifi_secrets.example.h` を `secrets/wifi_secrets.h` にコピーし、QX100 の SSID とパスワードを書く（`secrets/` は Git に入らない）
2. 通信の確認（任意）: Mac の Wi-Fi を QX100 につなぎ、`python3 tools/qx_probe.py`
3. 書き込み: StopWatch を USB でつなぎ、`cd firmware && pio run -e stopwatch -t upload -t monitor`
   - 書き込めないときは、電源ボタンを緑の LED が点滅するまで長押しして離す（ダウンロードモード）
4. QX100 の電源を入れる。Mac やスマホが QX100 につながっていたら切る

操作:
- **タップ**: その位置にピントを合わせる。枠をもう一度タップで解除。小さい緑の枠と振動 1 回 = 合った、赤い破線の枠と振動 2 回 = 合わなかった。**タッチ撮影が ON のときは、ピントが合うとそのままシャッターを切る**
- **左右フリック（ライブ）**: 露出補正を増減（右=明るく / 左=暗く）
- **上下フリック（ライブ）**: タッチ撮影の ON（上）/ OFF（下）。状態は上段中央に表示
- **赤（電源）ボタンを 1 回**: 全画角表示と丸窓表示（左右が切れる）の切り替え。2 回続けて押すと電源オフ
- **青ボタン**: メニュー。タイル状の一覧から選び、詳細画面で左右フリック=値・上下フリック=項目（端は循環）。一覧中央の「ボタン入替」で、メニューを開くボタンを青↔黄に入れ替えできる（本体に保存）
- 画面上に撮影情報の HUD（焦点距離＋W–T ズーム目盛り、StopWatch の電池、モード/SS/F/露出補正/WB）。撮影時はライブ枠が一瞬白く光る
- 撮影は QX 本体のシャッターボタン、またはタッチ撮影（上記）で行う

プロトコル部分のテスト: `cd firmware && pio test -e native`

## 使っているライブラリ
- M5Unified / M5GFX（M5Stack）、ArduinoJson
- esp_new_jpeg（Espressif、`firmware/lib/esp_new_jpeg` に同梱。Espressif 製品での利用に限るライセンス。`firmware/lib/esp_new_jpeg/LICENSE` を参照）

## ライセンスと免責
- 本リポジトリのコード（`firmware/src`・`firmware/include`・`firmware/test`・`tools/` など、作者が書いた部分）は **Apache License 2.0** で提供します（`LICENSE`／`NOTICE` 参照）。
- 同梱の `firmware/lib/esp_new_jpeg` は Espressif の別ライセンス（ESPRESSIF MIT License。Espressif 製品での利用に限る。`firmware/lib/esp_new_jpeg/LICENSE` 参照）。利用ライブラリ（M5Unified / M5GFX / ArduinoJson 等）はそれぞれのライセンスに従います。
- **無保証・自己責任**：本ソフトウェアは「現状のまま（AS IS）」提供され、明示・黙示を問わずいかなる保証もありません。本ソフトウェアの利用または利用不能によって生じたいかなる損害についても、作者は責任を負いません。
- 本プロジェクトは個人の非公式なものです。Sony・M5Stack・Espressif 等の名称・商標は各権利者に帰属し、これらの企業とは一切関係ありません。各機器・API は、各社の利用規約・適用法令の範囲で、自己責任でご利用ください。
