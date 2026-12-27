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
