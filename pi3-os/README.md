# ビルドと操作

実機試験の構成はRaspberry Pi 3 Model Bと有線LAN対応デバッグ版です。
通常版はオフラインで、HDMIとUSBキーボードから操作します。
どちらもモデルをSDカードに収め、電源投入後に自動で推論を開始します。

## ビルド環境

Linux x86_64の専用環境で実行します。実験にはDockerの `debian:bookworm-slim` を使いました。
このディレクトリ（`pi3-os`）を `/src` として読み取り専用でマウントし、Linuxファイルシステム上の `/work` を作業先にします。
初回はネットワーク接続が必要です。以下はコンテナ内のbashで実行します。

```bash
apt-get update
DEBIAN_FRONTEND=noninteractive apt-get -y --no-install-recommends install \
  build-essential git wget curl ca-certificates python3 file bc cpio unzip rsync \
  bison flex gawk xz-utils patch perl tar gzip sed debianutils libssl-dev \
  libncurses-dev libelf-dev libarchive-tools zstd locales cmake ninja-build \
  pkg-config gettext-base bzip2 qemu-system-arm qemu-user device-tree-compiler \
  mtools dosfstools e2fsprogs fontforge-nox unifont openssh-client dropbear-bin
```

## デバッグ版を作る

操作用PCでEd25519鍵を用意します。新しく作る場合は未使用のファイル名を指定してください。
以下はOpenSSHの例です。

```sh
ssh-keygen -t ed25519 -f ~/.ssh/pi3_debug
```

公開鍵 `pi3_debug.pub` だけをビルド環境の `/work/pi3_debug.pub` に渡し、空の出力先を指定します。

```bash
JOBS=10 bash /src/build.sh /work/debug /work/pi3_debug.pub
cd /work/debug/output/images
sha256sum -c sdcard.img.sha256
python3 /src/qemu-check.py sdcard.img rules
```

[build.sh](build.sh)がBuildroot、Linux、ファームウェア、llama.cpp、GGUFを取得し、固定したSHA-256と照合します。
[post-build.sh](board/post-build.sh)が常駐プログラムをクロスビルドし、[post-image.sh](board/post-image.sh)が起動、システム、モデル、データの4領域をまとめます。
最後に[check-image.py](check-image.py)が生成物から各領域とモデルを読み戻します。

デバッグ版では機器固有のSSHホスト秘密鍵が `/work/debug/device/host` とイメージ内に入ります。
機器ごとに作業先を分け、イメージと作業ディレクトリは非公開で管理してください。
毎回の生成物には固有の識別子などが入るため、ハッシュ値は同じビルドの `sdcard.img.sha256` と照合します。

## 通常版を作る場合

第2引数を省き、別の空の作業先を指定します。

```bash
JOBS=10 bash /src/build.sh /work/release
cd /work/release/output/images
sha256sum -c sdcard.img.sha256
python3 /src/qemu-check.py sdcard.img rules
```

## PCで推論と制御を個別に試す

デバッグ版のビルドで取得したモデルとllama.cppを使い、Linux x86_64用の実行ファイルを別の作業先に作れます。
次の試験はLinuxコンテナ内で実行します。最後の試験ではテスト専用の温度ファイルに不正な値を入れ、停止と消灯を確認します。

```bash
cd /src
assets=/work/debug/assets
target=/work/native
cmake -GNinja -S runtime -B "$target" -DLLAMA_SRC="$assets/llama" -DCMAKE_BUILD_TYPE=Release
ninja -C "$target" -j4 aid controld
python3 test-ops.py "$target/aid" "$assets/qwen.gguf"
python3 test-ops.py "$target/controld"
python3 test-automation.py "$target/aid" "$assets/qwen.gguf" "$target/controld"
cc -std=c11 -Os -Wall -Wextra -Werror -DCPU_TEMP_PATH="\"$target/sensor\"" runtime/controld.c -o "$target/controld-test"
python3 test-automation.py "$target/aid" "$assets/qwen.gguf" "$target/controld-test" "$target/sensor"
```

## SDカードを使う前の試験

[qemu-check.py](qemu-check.py)はイメージのコピーを使い、カーネルとデバイスツリーをQEMUの `raspi3b` に渡します。
シリアル表示に切り替え、エミュレーション中だけ待ち時間を延長します。ファームウェア、給電、実機の起動時間はこの試験では評価できません。

| 引数 | 確認内容 |
|---|---|
| `rules` | 起動時の推論、仮想温度の条件生成、承認、制御、停止と消灯 |
| `chat` | 端末からの質問と応答 |
| `missing` | モデル領域がない場合の保守モード |
| `corrupt` | モデル先頭の破損を部分照合で検出 |
| `full-corrupt` | 先頭から8,192バイトの位置の破損を全体照合で検出 |

標準の起動引数 `pi3.verify=quick` では、サイズと先頭、中央、末尾の各4KiBを照合します。
対象外の位置にある破損を見落とす可能性があります。
毎回モデル全体をSHA-256で照合する場合は、起動領域の `cmdline.txt` で `pi3.verify=full` に変更します。

## 実機の起動とSSH

書き込み先のmicroSDカードの内容は消えます。対象と容量を確認し、作成した `sdcard.img` をディスクイメージとしてカード全体に書き込みます。
デバッグ版はPiをPCと同じDHCP対応LANに有線接続して起動します。

ビルド環境の `/work/debug/device/known_hosts` をPCの `~/.ssh/pi3_known_hosts` にコピーします。
PCの `~/.ssh/config` に次の接続先を設定します。名前解決ができない場合は `HostName` にルーターが割り当てたアドレスを指定します。

```text
Host pi3-ai
    HostName pi3-ai.local
    User debug
    IdentityFile ~/.ssh/pi3_debug
    IdentitiesOnly yes
    HostKeyAlias pi3-ai
    UserKnownHostsFile ~/.ssh/pi3_known_hosts
    StrictHostKeyChecking yes
```

PCで起動状態を確認してから接続します。SSHはAIの初期化と並行して起動するため、操作開始の目印は `OS ready` です。

```sh
ssh pi3-ai pi3-status
ssh pi3-ai
```

### USBキーボードとマウスの確認

PCから `ssh pi3-ai pi3-status --usb` で一覧を取得します。
`ssh pi3-ai pi3-status --usb-watch` は1秒ごとに調べ、初回と一覧が変化したときに表示します。Ctrl+Cで終了します。
更新前のSDでも、リポジトリ直下のbashから `ssh pi3-ai sh -s -- --usb < pi3-os/board/pi3-status` で一時実行できます。

arm64のsysfsからUSB接続の入力機能をevent単位で判定します。
同じ機器が複数行になる場合があります。キーコード数は1～255の範囲、ボタン数は左からタスクまでの標準8種を集計します。
LEDと縦横ホイールはドライバが申告した機能です。物理的な動作は別途確認してください。
この一覧の取得ではキー入力の記録やLEDへの書き込みは行いません。
Linuxでの模擬試験は `python3 pi3-os/test-usb.py` で実行します。

### マウス入力とキーボードのLED

USB制御を組み込んだデバッグ版で、PCから実行します。

```sh
ssh pi3-ai pi3-usb mouse 30
ssh pi3-ai pi3-usb led numlock status
ssh pi3-ai pi3-usb led numlock pulse
ssh pi3-ai pi3-usb led capslock on
ssh pi3-ai pi3-usb led capslock off
```

`mouse` は1～300秒間（省略時30秒）、相対移動量 `dx` と `dy`、ボタンの押下（1）と解放（0）、縦横ホイールの変化を出力します。
高分解能の `wheel_hi_res` と `hwheel_hi_res` は通常のホイール値とは別の表現なので、両方を加算しないでください。
取り外しや入力欠落で終了したら再実行します。

`led` の対象は `numlock`、`capslock`、`scrolllock` です。
`on` と `off` は指定した状態にします。`pulse` は現在の状態を2秒間反転し、SSHが切れてもサービス側で元に戻します。
応答はLinuxが保持するLED状態です。実際の点灯は目視で確認します。

デバッグ用サービスは要求ごとに対応するUSB機器を探し、複数の候補がある場合は操作を拒否します。
SSHユーザーにはデバイスファイルの権限を付与せず、専用ソケットを介してマウスのイベントとLED操作だけを提供します。

### 常駐AIが書いたプログラムでNumLockを操作する

SSHでPiに接続し、次のコマンドを実行します。

```sh
program=$(mktemp /tmp/mouse.XXXXXX) &&
pi3-rule code '左クリック(left)で点灯、右クリック(right)で消灯。この2つだけ。' > "$program" &&
pi3-usb run "$program" left=1 right=0
```

`pi3-rule code` はPi上の常駐モデルに条件分岐を生成させます。出力は再起動で消える一時ファイルに保存します。
使える構文はボタンの押下を条件としたPythonの `if` と `elif`、`numlock` への0か1の代入です。最大4分岐で、同じボタンの重複を拒否します。

`pi3-usb run` はCでこの構文だけを読み取り、8種類のボタンを一つずつ試します。
`left=1 right=0` は検査の期待値です。ほかの6ボタンは状態を変えないことが条件です。
プログラムと検査結果を確認し、`CONFIRM` の後に `YES` を入力すると、検査した分岐を使って制御を開始します。
ボタンの解放、移動、ホイール操作は対象外です。
240秒で終了します。途中で止めるにはCtrl+Cか、別のSSH接続で `pi3-usb stop` を実行します。
終了時にNumLockを実行前の状態へ戻します。キーボードを抜いた場合など、復元できないときはエラーになります。

### 生成済みのプログラムに点滅と速度調整を追加する

上で作成したファイルを同じ接続で改造する例です。
元のファイルを変更せず、各回の入力に原文を含めます。5回の出力をPi上で別のファイルにまとめます。

```sh
original="$program"
modified=$(mktemp /tmp/blink.XXXXXX) && {
pi3-rule block "$original" left 'For the left mouse button, turn numlock on and start the timer.' &&
pi3-rule block "$original" right 'For the right mouse button, turn numlock off and stop the timer.' &&
pi3-rule block "$original" wheel_up 'Change the interval variable only, not numlock. Decrement interval.' &&
pi3-rule block "$original" wheel_down 'For wheel_down, only update the variable interval. Lengthen it by 100.' &&
pi3-rule block "$original" tick 'On tick, invert numlock by subtracting the current LED state from 1.'
} > "$modified" && pi3-usb blink "$modified"
```

一括での改造を試す場合は `pi3-rule edit 元ファイル 指示文` を使います。
生成時にイベント名と代入の行数を文法で制約し、モデルが各行の代入や加減算を選びます。
対象は左ボタン、右ボタン、ホイールの上方向と下方向、タイマーの満了です。
OS側でタイマーとLEDの状態を保持し、生成した分岐に従って更新します。

`pi3-usb blink` は5イベント、LEDとタイマーの各2状態、11段階の間隔を組み合わせて220通りを検査します。
不合格の処理があれば、Pi上で自動修正と再検査を行います。
全件合格後に最後のコードを確認して `YES` と入力します。
左クリックで点滅を開始し、右クリックで消灯します。
点灯と消灯の切り替え間隔は初期値500ミリ秒、上に1段で100ミリ秒短く、下に1段で100ミリ秒長くなります。
下限は200ミリ秒、上限は1,200ミリ秒です。1周期はこの間隔の2倍です。
通常の縦ホイール信号だけを使い、高分解能の信号は重複して数えません。
停止方法と時間制限は `pi3-usb run` と共通です。

### 点滅プログラムの自動修正

実行せずに修正結果を保存する場合は、Pi上で次のコマンドを使います。

```sh
checked=$(pi3-usb repair "$modified") && cat "$checked"
```

合格時だけ、標準出力に一時ファイルのパスを返します。
原文と検査結果、AIへの問い合わせ、修正候補は標準エラー出力に表示します。
保存したコードを実行するときは `pi3-usb blink "$checked"` で再検査し、内容を確認して承認します。

両コマンドは同じ検査器を使います。
正しい場合はAIを呼びません。
誤りがある場合は、検査器が操作ごとに失敗例を選び、入力、実際の結果、期待値を記録します。
ホイールでは期待値と入力の差も求め、失敗した分岐と検査結果を常駐AIに渡します。
AIが書いた分岐だけを差し替え、毎回220通りを検査します。
その操作の全条件が通るまで次の操作に進みません。
再試行では直前の候補の検査結果を使い、1操作につき最大3回で打ち切ります。
元ファイルは変更しません。`blink` での修正はメモリー上だけで、`repair` の保存先も再起動で消えます。

対象は点滅用の限定構文で読み取れるプログラムです。
構文違反やAIとの通信失敗、修正回数の上限に達した場合は、機器を操作せず終了します。
従来のボタン専用の `pi3-usb run` には自動修正を適用しません。

### 温度制御

Pi側で次の指示を入力します。

```sh
pi3-rule cpu '49℃以上でLEDを点灯し、46℃以下で消灯'
```

両方の温度と開始時の点灯状態を確認し、30秒以内に同じ接続で `YES` または `NO` を入力します。
承認した場合は状態を調べ、停止後の `auto=stopped virtualLED=OFF` まで確認します。

```sh
pi3-rule status
pi3-rule stop
pi3-rule status
```

実温度に関係なく境界を試す場合は `pi3-rule sim 'on=30 off=27'`、AIを通さず同じ値で比較する場合は `pi3-rule form sim 'on=30 off=27'` を使います。
HDMIの操作画面では7で条件入力、8で状態確認、9で停止します。入力例は `sim on=30 off=27` です。

## PCでログを回収する

鍵をSSHエージェントなどで非対話利用できる状態にして、リポジトリ直下から実行します。

```sh
python3 pi3-os/measure-boot.py --output ~/pi3-private-logs
```

[measure-boot.py](measure-boot.py)は[capture-boot.sh](capture-boot.sh)をSSHで実行します。
`--previous` に前回の起動IDを指定すると、別の起動を待ちます。生ログには機器情報が含まれるためリポジトリの外に保存します。
[compare-boot.sh](compare-boot.sh)はCPU上限を一時的に切り替える負荷試験です。通常のログ取得には使いません。

[第1段階の結果](../RESULTS.md) ｜ [制御の仕組み](../CONTROL.md)
