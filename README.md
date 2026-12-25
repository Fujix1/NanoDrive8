# Nano Drive 8 Music Player

<img width="1980" height="1170" alt="nd8" src="https://github.com/user-attachments/assets/b06bdf91-a848-4d1e-8800-70cc120f9cc6" />


## Nano Drive 8 とは何？ / What is Nano Drive 8?

Nano Drive 8 は、USB 電源だけで動くコンパクトな FM 音源 + ADPCM 音源再生キットです。MDX, VGM, VGZ, ZMS (v2), ZMD (v2), MID フォーマットに対応しています。また、PC や Mac などから USB Serial で制御したり、MIDI キーボードで演奏することができます。

NanoDrive 8 is an MDX/VGM music player powered by an ESP32-S3 microcontroller. You can play files directly from an SD card, send music data from a PC, Mac, or Linux computer using various tools, and connect MIDI devices. It’s designed to play music from systems such as those equipped with the YM2151 FM sound chip and OKI MSM6258 ADPCM chip, as well as arcade machines.

From firmware version 1.2, ZMS and ZMD files of Z-MUSIC are preliminary supported.

### ハードウェア構成 / Hardware

- FM 音源 / FM Sound Chip: YM2151
- ADPCM 音源 / ADPCM Sound Chip: OKI MSM6258
- 制御マイコン / Controller: ESP32-S3

### 最大ファイルサイズ / Max File Size

- VGM: 制限なし / No limit
- VGZ: 解凍した VGM ファイルが 6MB まで / Original decompressed vgm is up to 6 MB
- MDX: 256KB
- PDX: 1.2MB (これより大きいものは missing と表示されます)
- ZMS v2: 256KB
- ZMD v2: 256KB
- ZPD: 1.2MB (これより大きいものは missing と表示されます)
- MID: 256KB

### 設定オプション

| 項目 | 説明 |
| --- | --- |
| Language | 言語設定 |
| シャッフル | ランダム再生設定です。曲全体、カレントディレクトリ内だけを選択できます |
| PCM | ADPCMのフィルタ処理を選択します<br>- RAWデータ: ファイル内のデータをそのまま送信<br>- 再サンプル: ADPCM を PCM に一旦解凍し DC 調整して再エンコードします<br> - 実機風フィルタ: 実機風のバンドパスフィルタを適用します |
| 曲ループ | 曲内のフレーズを何回ループするか指定します |
| リピート | 同じ曲や同じフォルダを繰り返し再生できます |
| スクロール | 画面のスクロールするラベルのスクロール回数を指定します |
| 起動時 | 起動したとき再生する曲を指定します |
| フェードアウト | フェードアウトの秒数を指定します |
| 再生ホールド | 曲選択時にすぐ再生せず、OKボタンを押すまで待機します |
| 出力増幅 | 視聴環境に応じて0 ~ 9dBを指定します |
| YM2151 パン | YM2151 の左右CHを入れ替えます |
| M6258 パン | OKIM6258 の左右CHを入れ替えます |
| LED明度 | チャンネルマスクのLEDの明るさを指定します |
| キーオン色 | ビジュアル表示のキーボードのキーオン色を指定します |
| キー割り当て | キーの割当を変更します<br>セット1: 表示切り替え、ブラウザ、メニュー<br>セット2: 次ディレクトリ、ブラウザ、メニュー |
| 画面方向 * | ビジュアル表示の向きを左向き右向きから選びます。要再起動 |
| MIDI遅延補正 | MIDI送信時のずれを補正します |
| MIDI出力 | マルティティンバーの出力を切り替えます。自動にすると2つのMIDI系統があるときは両方に配信します |

### キー組み合わせ操作

``FUNC``キーを押しながら、エンコーダーを回すとディレクトリ単位の移動ができます。
``FUNC``キー＋``SUB``キーまたは``OK``キーでそのディレクトリの音量を補正できます。補正値は `setting.json` に保存されます。

### フォルダごとの音量

曲を入れたフォルダの `setting.json` に `{"volume": 3}` のように指定します。
`volume` は −20〜+6 の整数で、メイン出力の基準音量 −6 dB に足す相対値です。
`-20` で −26 dB、`0` で −6 dB、`6` で 0 dB になります。
設定ファイルがない場合、値が範囲外の場合、旧形式の `att` のみの場合は −6 dB です。

## 対応する MDX のいろいろな機能

- ADPCM バンク切り替え
- LZX 圧縮された MDX と PDX
- PCM1: ADPCM データを PDX からそのまま送信します。$E8 フラグがない場合は音量設定無視、$E8 があれば音量設定が反映されます
- PCM8/PCM8A: F0～F12 に対応します。ADPCM、16-bit PCM、8-bit PCM を 12-bit PCM に変換してミックスし、15.625kHz の ADPCM として実チップへ送信します。20.833kHz / 31.25kHz のデータは線形補間で 15.625kHz にダウンサンプリングします。処理の精度のため 15.625kHz が最も音質がよくなります。なお、F13 以降(PCM8++)には対応していません
- PCM8A ADPCM 音量設定: V0-15 と @v0-128 に対応。@v は一部解釈違いがあります。MPCM 互換 API による音程変換は未対応です（MDX 仕様不明）
- フェードアウト: TL はいじらずデジタルボリューム側で制御します。PCM も揃ってミュートされます
- MXDRV16y: 対応。テストは不完全なので正しく鳴らないものがあるかもしれません
- 実装は `portable_mdx` の処理を一部参照しています。さらに規格の拡張に合わせて再生できるようにさまざな改造をしています
- ADPCM チップのクロックは 8MHz と 4MHz に対応します

## VGM と ADPCM のポップノイズについて

一部ゲームの ADPCM データはオリジナルでも DC を中央に保持できいないものが存在します（あすか120％など）。このデータはドラムなどの音にブツブツ音が混ざります。

各実装ではおのおのの工夫により DC の急激な変化によるノイズを抑えているようです。本実装では 再サンプルモードにてハイパスフィルタ適用により DC 成分を除去しています。
<br><br>

## MDX の互換性について

予想外の動作をしたり再生できない MDX ファイルが一部存在しますのであらかじめご了承ください。歴史的経緯により MDX には様々な拡張、バリエーション、実装などが存在しており全て把握できていません。

もし、特定の MDX が鳴らないというお知らせを頂ける場合は、お手数ですがそのファイル、どの MDX 環境で鳴らすものか、本来どう鳴るかの参照物なども揃えていただけると大変助かります。また、お知らせをいただいても対応できる保証はできません。
作者はすでに燃え尽きています。
<br><br>

## ADPCM 処理について

### ステレオ化
- ADPCM ステレオはデジタルボリュームによって対応しています。実機のトランジスタを使った回路とは構成が異なります。

### フィルタリング設定

#### 1) RAWデータ
- VGM と MDX PCM1 では曲内データをそのまま ADPCM チップへ送信します。PCM8 では再エンコードとなります。

#### 2) 再エンコード
- ADPCM データを一旦 PCM に戻し、ミキシングと必要に応じて DC 除去を行い再エンコードします。ポップアップノイズをほぼ消すことができます。

#### 3) 実機風フィルタ
- 再エンコード時に実機風 ADPCM バンドパスフィルタ処理をソフトウェアで適用します。以下の周波数特性です。

### 実機風ハイパスフィルタ
 
 183Hz 1次

### 実機風ローパスフィルタ

Outside X68000 CZ-600CE コントロール回路図より導出

![LPF](imgs/lpf.png)

-  1kHz: 0.03dB
-  2kHz: −0.15dB
-  3kHz: −1.26dB
-  3.7kHz: −2.86dB
-  4kHz: −3.71dB
-  5kHz: −6.94dB
-  6kHz: −10.26dB
-  7.8125kHz: −15.73dB
-  10kHz: −21.27dB
-  15.625kHz: −31.94dB
<br><br>
## フォルダ別音量設定(ファームウェア v1.0.9以降)

``setting.json`` ファイルを各ディレクトリに配置すると同じ階層の曲一律で音量調整できます。書式は、

```
{“volume”: nn}
```

``nn`` は -20 から 6 で増減するdB値です。
再生中に FUNK キーを押しながら、SUB、または OK キーにより直接音量を調整できます。調整値は ``setting.json``に保存されます。


## Z-MUSIC のサポート(ファームウェア v1.1.0以降）

ファームウェアv1.1より、Z-MUSIC Version 2 の .ZMS, .ZMD, .PDZ の再生をサポートしました。
設定画面でモードを"MIDIモード"にすると NanoDrive 8はUSBホスト（親機）として動作します。USB OTG 分岐ケーブルを使用し外部 MIDI 音源を接続すると、MIDI対応Z-MUSICファイル、スタンダードMIDIの.midファイルの再生が有効になります。

## 外部 MIDI 機器の使用について

USB-OTG ケーブルを使用し、ND8をMIDIモードに設定します。MIDI機器のインタフェースに応じて、USB-MIDI 変換器などを使用してください。中華の謎変換器は処理が遅く動作しません。
USB-OTG ケーブルによっては動作しないものがあるようです。

### 動作確認がとれた USB-OTG ケーブル

- SinLoon 100W PD充電対応 2 in 1 Type-Cオス-USB-Aメス変換ケーブル https://www.amazon.co.jp/dp/B0F53Y92H2
- USB C OTG ケーブル電話アダプター 2 in 1 タイプ https://ja.aliexpress.com/item/1005006878883413.html
<img width="325" alt="" src="https://github.com/user-attachments/assets/1509defe-2a8f-4ce1-9e88-a3f7db34a935" />



### 動作しない USB-OTG ケーブル

- Easi-Cable OTGケーブル https://www.amazon.co.jp/dp/B00X3MUBZG
- RouteR PD給電対応 OTGケーブル
<img width="325" alt="otg" src="https://github.com/user-attachments/assets/64657f28-089f-4551-82e5-2b715a407a79" />


### 動作確認済み USB->MIDI 変換ケーブル

- Roland UM-ONE mk2
- Roland UM-1X

### 動作しない USB->MIDI 変換ケーブル

- ノーブランド変換ケーブル
<img width="325" height="216" alt="image" src="https://github.com/user-attachments/assets/f97c195a-bb25-4852-9844-5748b2758e59" />

<br><br>


## FAQ

- SDに入れられる最大曲数は?

  ファームウェア v1.0.8 以降は約 10,000 程度、それ以前は 6,000 程度です。多すぎると表示が乱れたり再起動がおきます。

- ある曲の再生が変なんですけど?

  別な MDX プレーヤーでも再生してみてください。ファイル自体が変なことが非常に多くあります。


## ライセンスについて

このリポジトリ内の自作コードは、特記がない限り BSD 3-Clause License で提供します。詳細は [LICENSE](LICENSE) を参照してください。

ただし、以下のファイルはこの BSD 3-Clause License の対象外です。

- `src/mdx.cpp`
- `include/mdx.h`

これらのファイルは `portable_mdx` を参考にしつつ、さらにそれ以前の歴史的な MXDRV/MDX 関連実装の流れを踏まえたロジックを含みます。
MDX 自体は X68000 時代の経緯を持つ形式であり、その周辺実装には権利関係が現代的な形で明文化されていないものが含まれるため、このリポジトリでは`mdx` 関連部分を再ライセンスしていません。

参考リポジトリ:
https://github.com/yosshin4004/portable_mdx

また、`src/okim6258.cpp` および `include/okim6258.h` には MAME の`okim6258` 実装に由来するロジックが含まれています。LZEXE 由来の展開ロジックを使用する箇所は、Fabrice Bellard 氏による MIT ライセンスのLZEXE オリジナルソースコードを根拠としています。これらはファイル内の表記および [license.txt](license.txt) の通知に従ってください。

ZMD v2 の再生実装は、Z-MUSIC SYSTEM v2.08（`kg68k/zmusic2`）の仕様とドライバの動作を参照しています。原版 Z-MUSIC SYSTEM および `src/zmusic/zmusic.c` に収録した既定 FM 音色データの著作権は、西川善司（ZENJI SOFT、© 1991, 1992, 1993, 1994）に帰属します。
検証に使う原版のソースとマニュアルは `reference/zmusic2/` に収録しています。取得元は `kg68k/zmusic2` の `652c77abb323d9f849037cade848c22f4494edd3` です。利用条件は同ディレクトリの `README.md` を参照してください。

その他の外部ライブラリ、フォント、および帰属表示については [license.txt](license.txt) を参照してください。

## マニュアル / Manual

[manual_8.pdf](https://github.com/user-attachments/files/34307420/manual_8.pdf)

## 回路図 / Schematic

[nd8_schematic.pdf](https://github.com/user-attachments/files/34539409/nd8_schematic.pdf)


## License

Unless otherwise noted, the original source code in this repository authored for the Nano Drive project is licensed under the BSD 3-Clause License. See [LICENSE](LICENSE).

The following files are excluded from that BSD 3-Clause grant and remain subject to their original notices and upstream origins:

- `src/mdx.cpp`
- `include/mdx.h`

These files include logic derived from `portable_mdx` and other historical MXDRV/MDX-related sources. Their upstream rights history is not considered
sufficiently clear for relicensing by this repository, so they are excluded from the repository-level BSD 3-Clause grant.

Reference repository:
https://github.com/yosshin4004/portable_mdx

Some other files include code derived from third-party BSD/MIT-compatible sources. For example, `src/okim6258.cpp` and `include/okim6258.h` include logic derived from MAME's `okim6258` implementation and carry their own attribution notices. LZEXE-derived decompression logic, where used, is based on Fabrice Bellard's MIT-licensed original LZEXE source code.

The ZMD v2 player references the Z-MUSIC SYSTEM v2.08 format and driver behavior (`kg68k/zmusic2`). The original Z-MUSIC SYSTEM and the default FM voice data included in `src/zmusic/zmusic.c` are copyright © 1991, 1992, 1993, 1994 Zenji Nishikawa (ZENJI SOFT).
The reference sources and manuals under `reference/zmusic2/` come from `kg68k/zmusic2` at commit `652c77abb323d9f849037cade848c22f4494edd3`. See the upstream `README.md` in that directory for the terms of use.

Third-party libraries, fonts, and attribution notices used by this project are listed in [license.txt](license.txt).


## 謝辞

実装に必要な情報や不明な点についてヘルプをいただいた皆さま、ウェブサイト様に感謝いたします。

- [mxdrv@ウィキ](https://w.atwiki.jp/mxdrv/)
- [portalbe_mdx](https://github.com/yosshin4004/portable_mdx)
- Kappy さん
- X上で情報提供いただいた多くの方々


## バグMDXメモ
- PRO1.MDX: トラック7で28秒過ぎの音色指定 FD03 が間違って FF03 になってテンポが激遅になる。
