#pragma once

// ==========================================
// 機密情報・環境固有設定テンプレート
// このファイルを "secrets.h" にコピーして書き換えて使用してください
// ==========================================

// 1. 自宅Wi-Fi（2.4GHz帯）
#define WIFI_SSID     "YOUR_24GHZ_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

// 2. 監視対象デバイス
#define SWITCHBOT_HUB2_MAC "xx:xx:xx:xx:xx:xx"
#define EOLIA_IP_ADDR      192, 168, 1, 18

// 3. GAS Webhook 連携設定
#define GAS_WEBHOOK_URL "https://script.google.com/macros/s/YOUR_DEPLOY_ID/exec"
#define BLE_AUTH_TOKEN  "YOUR_SECRET_TOKEN"
