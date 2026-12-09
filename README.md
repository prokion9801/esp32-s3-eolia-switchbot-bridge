# ESP32-S3 SwitchBot Hub 2 BLE & Panasonic Eolia ECHONET Lite Bridge

ESP32-S3（Arduino / C++）単体で24時間常時稼働し、以下の監視・クラウド連携を行うブリッジファームウェアです。

- **SwitchBot ハブ2（BLE パッシブスキャン）**: NimBLE を用いて 19バイト Manufacturer Data から温度（0.1℃単位）・相対湿度（1%単位）をデコードし、Tetens の式で容積絶対湿度（g/m³）を算出。変化時のみ GAS Webhook へ送信。
- **パナソニック エオリア CS-GX220D（ECHONET Lite / UDP 3610）**: マルチキャスト（`224.0.23.0:3610`）の自発状態変化通知（`INF`）とユニキャスト `Get` を単一ソケットで受信し、室内温度（`0xBB`）を補完して GAS へ通知。

## セットアップ

1. `secrets.example.h` を複製して `secrets.h` を作成し、Wi-Fi 情報・対象機器の MAC/IP・GAS URL・トークンを設定します。
2. Arduino IDE に `esp32` ボードパッケージおよび `NimBLE-Arduino`（2.x系）を導入します。
3. ボード設定を `ESP32S3 Dev Module`（`USB CDC On Boot: Disabled`）に設定し、基板の `UART` 側 USB ポートへ書き込みます。
