# Legacy Synth Wrapper

お手持ちの Roland Virtual Sound Canvas 3（VSC3）を、Windows 10 / 11（64bit）で当時のまま動かすための非公式ツールです。

*An unofficial tool that runs your own copy of Roland Virtual Sound Canvas 3 (VSC3) unmodified on 64-bit Windows 10/11, on top of a small Wine-style emulation layer. Not affiliated with Roland Corporation. No Roland files are included.*

<img width="796" height="533" alt="image" src="https://github.com/user-attachments/assets/cbcdba9e-47c6-4474-8d72-0a83bd81c3a4" />

## VSC3 とは？

Roland Virtual Sound Canvas 3（VSC3）は、Roland（EDIROL）が1990年代後半から2000年代にかけて出していた、Windows 用のソフトウェア音源です。
DTM の定番だった音源モジュール「Sound Canvas」シリーズの音を、ハードウェアなしでパソコンだけで鳴らせます。

- GS / GM 対応。当時の MIDI ファイルや、ゲームの BGM を Sound Canvas の音で再生できます
- SC-88Pro 相当の音色のほか、SC-55 系の音色セットにも切り替えられます
- MIDI ファイルを再生できるパネル（プレイヤー）付き。各パートの音色や音量の動きも表示されます
- ほかのアプリからは、Windows の MIDI 出力先として使えます

ただし、音源の本体が Windows XP 時代のドライバで作られているため、64bit の Windows 10 / 11 では動きません。
Legacy Synth Wrapper は、この VSC3 を改造せずに、そのまま Windows 10 / 11 で動かすためのツールです。

## 要点

- **VSC3 は一切改造していません。** VSC3 のファイルもプログラムも元のままで、エミュレーション層（Wine と同じ考え方）の上で動きます。
- **エミュレーション層は、VSC3 の使用許諾契約に触れないよう配慮して作りました。**（契約は、改変やリバースエンジニアリング・逆コンパイル・逆アセンブルによる二次的著作物の作成を禁止しています）
- **このリポジトリのコードに VSC3 のコードやデータは含まれていません。** VSC3 についての情報は、公開資料と、VSC3 を外から動かして見た OS の呼び出しだけで確かめています（[doc/SOURCES.txt](doc/SOURCES.txt)）。
- **Roland のファイルは含まれていません。** インストール時に、利用者自身の VSC3 CD-ROM とアップデータ（VSC323U.exe）から取り出して使います。
- Roland 株式会社とは関係のない、個人の非公式ツールです。無保証です。
- VSC 3.x → 3.23 アップデート・プログラム（VSC323U.exe）は、Roland のホームページからダウンロードできます。 https://www.roland.com/jp/

<img width="413" height="266" alt="image" src="https://github.com/user-attachments/assets/7ee0b190-f359-41f5-bea4-4fdcf3eec580" />

## できること

- VSC3 を従来の VSC3 として使えます。VSC3 付属のヘルパーアイコン、パネル、設定画面、ヘルプがそのまま動きます。
  - パネルは従来どおり MIDI ファイルのプレイヤーとして使え、SETUP から細かい設定も変更できます。AUDIO CONV で WAV への変換もできます。
- 外部のアプリ（Sekaiju など）から、MIDI ポート経由で VSC3 を鳴らせます。アプリの MIDI 出力に、次の2つのポートが出ます。
  - **Legacy Synth Wrapper** … VSC3 そのもの（GS / GM）
  - **Legacy Synth Wrapper MT-32** … SC-55 の MT-32 モード相当（GS の CM-64/32L 互換マップ、ch10 は CM-64/32L ドラムセット。Roland の公開資料にある GS の仕様だけで実現しています）
- 「Legacy Synth Wrapper の設定」で、MT-32 用のポートを MT-32 に近づけるオプションを選べます（既定はすべてオフ＝SC-55 の MT-32 モード相当）
  - All Sound Off（CC#120）を無視 / MT-32 のチャンネル配置 / MT-32 SysEx の変換 / MT-32 のパンの向き
- 同じ設定で、VSC パネル内蔵の MIDI プレイヤーの再生を MT-32 モードと通常モードで切り替えられます（「MT-32 に近づけるオプション」も反映されます）
- 同じ設定画面から、VSC3 の起動・再起動・終了と、VSC パネルの表示・非表示ができます
- 一部のプレイヤーが MIDI メッセージに残す不要なデータを取り除き、VSC3 の強制終了を防ぎます（既定オン、設定でオフにできます）
- Bluetooth イヤホンの切断など、再生デバイスがなくなったり変わったりしたときは、Windows の既定の再生デバイスに自動で切り替えて鳴らし続けます（VSC の設定の DirectSound のオン・オフどちらでも）
- 外部のアプリで再生している間にパネルを開いたり閉じたりしても、アプリが送った音色などの設定を引き継いで再生が続きます

使い方の詳細は [doc/README.txt](doc/README.txt) を見てください。

## インストール

1. [Releases](https://github.com/tamanegitaro/LegacySynthWrapper/releases) から `LegacySynthWrapper-Setup-<version>.zip` をダウンロードして展開します。
2. `LegacySynthWrapper-Setup-<version>.exe` を実行します（管理者権限が必要です）。
3. 「VSC3 の取り出し元」で、VSC3 の CD ドライブと VSC323U.exe を指定します。
4. 完了画面の「VSC を開始する」で、VSC のヘルパーアイコンが常駐します。

署名のない個人ビルドのため、SmartScreen やウイルス対策ソフトが警告を出すことがあります。

Windows の MIDI ドライバの登録枠（midi2〜midi9）に空きがないときは、セットアップが各枠の中身を表示します。ドライバのファイルが見つからない枠があれば、その中から使う枠を選べます（勝手に上書きはしません。元の登録はアンインストール時に戻します）。登録しなくてもインストールは完了し、VSC パネル内蔵の MIDI プレイヤーとしては使えます。詳しくは [doc/README.txt](doc/README.txt) のトラブルシューティングを見てください。

## 必要なもの

- VSC3 の CD-ROM
- VSC3 アップデータ VSC323U.exe（任意・推奨）
- Windows 10 / 11

## VSC3の入手方法

Roland Virtual Sound Canvas 3（VSC3）は、単体のパッケージを高値で買う必要はありません。
VSC3は、RolandやEDIROLの機材や、他社の音楽ソフトに同梱されていました。

### VSC3が同梱されていた製品（Windows版・国内版）

| 種類 | 製品名 | 同梱バージョン | 備考 |
|------|--------|----------------|------|
| ハードウェア | EDIROL UA-3D | 3.2 | |
| ハードウェア | EDIROL UA-3FX | 不明 | |
| ハードウェア | EDIROL UA-4FX | 不明 | 初期版のみ |
| ソフトウェア | Singer Song Writer Lite 3.0 for Windows | 3.0 | |
| ソフトウェア | Singer Song Writer Lite 4.0〜6.0 | 3.2 | |

中古なら2,000〜3,000円くらいで見つかると思います。早い者勝ちです！

どのバージョンでも、Roland公式のアップデーターで最新の3.23にできます。

> [!NOTE]
> 中古品は付属CDが欠けていることがあります。買う前に、出品写真や説明で付属CDが揃っているか確認してください。

## 仕組み

VSC3 の音源本体はカーネルドライバ（vsc.sys）で、64bit Windows には組み込めません。
Legacy Synth Wrapper は Wine と同じ考え方のエミュレーション層（`vscenv.dll`）で、足りない部分だけを用意します。

- **ユーザーモードの「カーネル」**（`src/env/ntoskrnl.c`, `iomgr.c`, `instr.c`）… vsc.sys が使うカーネル関数を Windows Driver Kit の説明どおりに実装し、通常のプロセスの中で動かします（Wine の ntoskrnl と同じ方式。特権命令の処理は Wine のコードを使用）
- **MME ドライバの読み込み**（`src/env/mmdrv.c`）… winmm と同じ手順で vscapi.dll を読み込みます
- **再生デバイスへの追従**（`src/env/waveout.c`, `dsound.c`）… VSC3 の音声出力（MME / DirectSound）を Windows の既定の再生デバイスに追従させます（デバイスの切断・切り替え時に開き直します）
- **起動**（`src/env/attach.c`, `loader.c`）… VSC の各プログラムを Windows に普通に起動させ、開始直前にエミュレーション層を読み込んで、OS の関数の呼び出し先だけを結び付けます。デバッグ API を使い、プログラムのコードは書き換えません
- **常駐本体**（`src/host.c`）… VSC3 付属の常駐プログラム（vsc32cnf.exe）を XP のログオン時と同じように動かし、アプリからの MIDI を受け取ります
- **MIDI ドライバ**（`src/vscmidi.c` → `lsynwrap.dll`）… 32bit / 64bit のアプリからの MIDI を共有メモリ経由で常駐本体に渡します

どの動作をどの情報源（Microsoft の公開資料 / Wine / 外から見た振る舞い）から作ったかは [doc/SOURCES.txt](doc/SOURCES.txt) に記録しています。

## ビルド

Linux（Ubuntu 24.04）でクロスコンパイルします。

```sh
sudo apt install gcc-mingw-w64-i686 gcc-mingw-w64-x86-64 libz-mingw-w64-dev nsis
git clone https://github.com/twogood/unshield ../unshield
sh build.sh           # UNSHIELD=<path> で unshield の場所を指定できます
```

`build/LegacySynthWrapper-Setup-<version>.exe` ができます。ビルドに Roland のファイルは必要ありません。

## フォルダ構成

| パス | 内容 |
|---|---|
| `src/env/` | エミュレーション層 vscenv.dll（LGPL-2.1+） |
| `src/host.c`, `src/appmidi.c` | 常駐本体（vscenv.dll に含まれる） |
| `src/mt32map.c` | MT-32 用のポート（SC-55 相当＋MT-32 に近づけるオプション） |
| `src/vscsynth.c` | 起動プログラム vscsynth.exe と設定画面（/config） |
| `src/vscmidi.c` | MIDI ドライバ lsynwrap.dll |
| `src/vsc3setup.c` | CD からの取り出し・ドライバ登録 |
| `src/testclient.c` | 開発用の再生テスト（配布物には含めない） |
| `installer/` | NSIS インストーラー スクリプト |
| `doc/` | 利用者向け README・注意事項（NOTICE.txt。インストーラーの最初に表示）・ライセンス一覧・情報源の記録 |
| `res/` | アイコン（独自に作成したもの。Roland の製品のデザインは使っていません） |

## ライセンス

GNU Lesser General Public License 2.1 以降（[LICENSE](LICENSE)）。
Wine 由来のコード（`src/env/instr.c`）を含みます。第三者コンポーネント（Wine、unshield、zlib、MD5、NSIS、mingw-w64 ランタイム）のライセンスは [doc/LICENSES.txt](doc/LICENSES.txt) にまとめています。

## 注意

- VSC3 は Roland の使用許諾契約に従って使ってください。
- VSC3 のファイルは、正規に入手した自分の CD からのみ使ってください。Roland のファイルをこのリポジトリや Issue に添付しないでください。
- 本ソフトウェアは Roland とは無関係の非公式なツールです。Roland に問い合わせないでください。
- 無保証です。使用によって生じた損害について、作者は責任を負いません（[doc/NOTICE.txt](doc/NOTICE.txt)）。
- Roland、Virtual Sound Canvas、SC-55、SC-88、MT-32 等は Roland 株式会社の商標です。
