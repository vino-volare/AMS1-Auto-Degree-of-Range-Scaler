# AMS1 Auto Degree of Range Scaler 
[![GitHub Release](https://img.shields.io/github/v/release/vino-volare/AMS1-Auto-Degree-of-Range-Scaler)](https://github.com/vino-volare/AMS1-Auto-Degree-of-Range-Scaler/releases)  
車両ごとにステアリング回転角レンジを自動でスケーリングするmod
## 必須環境
- automobilista1
- 他modで`dinput8.dll`を配置しオーバーライドしていないこと
## 導入
### zipをダウンロードした場合
解凍後に`artifacts\`内のファイル群をAMSフォルダに移動
### ビルドした場合
`.\target\artifacts\`内のファイル群をAMSフォルダに移動

## 設定
```ini
; at dor_scaler.ini

[Wheel]
Range=900 ; コントローラの回転角度レンジを指定
```

## 注意
- バンプストップはありません。フルロックより先もハンドルは回ります
- オンラインやリーグでは使用許可を確認してください
- 削除は `dinput8.dll` `dor_scaler.ini` `DorScaler.dll` を消してください

## ビルド
### 必須環境
- Windows
- Visual Studio Community以上の C++ デスクトップ開発環境
### 手順
1. rF1プラグインSDKの `InternalsPlugin.hpp` と `RFPluginObjects.hpp` を`.\src`に置く
2. このディレクトリをVisual Studio の`x86 Native Tools Command Prompt`で開き `build.bat` を実行
### アーティファクト
以下のファイル群が生成されます
```text
project/
├── dev/                            # 開発用
│   ├── dinput8.exp
│   ├── dinput8.lib
│   ├── DorScaler.exp
│   └── DorScaler.lib
├── output/                         # zip配布用
│   └── ams1_dor_scaler.zip
├── target/                         # 中身
│   ├── artifacts
│   │   ├── Plugins
│   │   │   └── DorScaler.dll
│   │   ├── dinput8.dll
│   │   └── dor_scaler.ini
│   ├── README.md
│   └── LICENSE.md
```