# zmk-config-nickeyTPS43

Nickey44（無印）に Azoteq TPS43 トラックパッドを左右両方へ追加し、
マイコンを XELBO（nRF52833、乾電池1本・昇圧内蔵）に置き換えた
構成の ZMK config。

- 右 = central（ZMK Studio 対応）、左 = peripheral
- 左 TPS43 は `zmk,input-split` で右へ転送
- 電池は単4×1。XELBO 内蔵昇圧のため BOOST 基板は不要

## 配線

TPS43 は cornotry-rnd のピッチ変換 FPC（6ピン、0.5mm → 2.54mm、
ストレート結線）経由で接続する。変換 FPC の 2.54mm 端の穴並びは
左から RDY / RST / GND / 3V3 / SCL / SDA。

| TPS43 | XELBO | 経路 |
|---|---|---|
| SDA | 裏面パッド P1.03 | 装着前に細線をはんだ、コンスルー隙間を南へ引き出し |
| SCL | 裏面パッド P0.22 | 同上 |
| RDY | D6 位置 P1.08 | 側面コンスルーピン上端から分岐 |
| 3V3 | 12番 3.3VOUT | 側面ピン上端から分岐（EXT_POWER 制御） |
| GND | 13番 GND | 側面ピン上端から分岐 |
| RST (NRST) | 未接続 | 内部プルアップあり。復帰は 3.3VOUT の電源再投入で代替 |
| 電池+ | 15番 BAT | ホルダー+ → 基板電池ソケット+ → 電源スイッチ → 基板バッテリー用スルーホール → 細線 → 15番 BAT |
| 電池- | 基板電池ソケット- | GND |

注意: 裏面パッドの対応は当初想定（SDA=P0.22 / SCL=P1.03）と逆で、
実機で動く割当は **SDA=P1.03 / SCL=P0.22**（2026-12-15 実機確認）。
内側スルーホール 16/17/18 は不使用。

I2C は 100kHz、nRF 内部プルアップ（typ 13kΩ、pinctrl `bias-pull-up`）
を使用。アドレス 0x74。

## 軸補正

モジュールの物理向きに合わせ、ファーム側で補正する。

- 右（パッド辺が北）: `switch-xy` + `invert-x` + `invert-y`
  （実測で指右→上／左→下／上→右／下→左だったため）
- 左（パッド辺が南、右と180度逆向き）: `switch-xy` のみ（推定、実機未確認）

## ビルド

Zephyr 4.1 / ZMK v0.4 系ツリーが必須（Zephyr 3.5 系では XELBO
ボード定義の include が無く不可）。

必要モジュール:

- [sekigon-gonnoc/zmk-component-xelbo](https://github.com/sekigon-gonnoc/zmk-component-xelbo)
- [geeksville/zmk_driver_azoteq](https://github.com/geeksville/zmk_driver_azoteq)
- [sekigon-gonnoc/zmk-feature-non-lipo-battery-management](https://github.com/sekigon-gonnoc/zmk-feature-non-lipo-battery-management)

`config/west.yml` に manifest を同梱している。west ワークスペースで
`west init -l config` → `west update` したうえで、モジュールを
`ZMK_EXTRA_MODULES` に渡してビルドする。

右（central、Studio 込み）:

```sh
west build -s zmk/app -b xelbo -- \
  -DSHIELD=nickey_tps43_r \
  -DZMK_CONFIG=$PWD/config \
  -DZMK_EXTRA_MODULES="$PWD/modules/zmk-component-xelbo;$PWD/modules/zmk_driver_azoteq;$PWD/modules/zmk-feature-non-lipo-battery-management" \
  -DCONFIG_ZMK_STUDIO=y
```

左（peripheral）:

```sh
west build -s zmk/app -b xelbo -- \
  -DSHIELD=nickey_tps43_l \
  -DZMK_CONFIG=$PWD/config \
  -DZMK_EXTRA_MODULES="$PWD/modules/zmk-component-xelbo;$PWD/modules/zmk_driver_azoteq;$PWD/modules/zmk-feature-non-lipo-battery-management"
```

容量実測（2026-12-13）: 右 Flash 65.36% / RAM 55.79%、
左 Flash 48.02% / RAM 29.30%。

## MyKeebStudio 対応版（rip-mykeebstudio ブランチ）

感度・rotation を MyKeebStudio から左右別々に調整できる版。
cormoran の runtime input processor を右 central の両リスナー
（右 TPS43／左 split 入力）に挿入している。

カスタム RPC サブシステム（`zmk.custom`、studio proto field 100）は
公式 ZMK v0.4 系に無いため、自前モジュール
`modules/zmk-studio-custom-rpc/`（このリポジトリ内、MIT）で実装した。
nanopb の `pb_decode`／`pb_encode` をリンカ `--wrap` で横取りして
field 100 をディスパッチする方式で、ZMK ツリー本体は無変更。

追加モジュール（`config/west.yml` 記載、`west update` で取得）:

- [cormoran/zmk-module-runtime-input-processor](https://github.com/cormoran/zmk-module-runtime-input-processor)
- [cormoran/zmk-feature-custom-settings](https://github.com/cormoran/zmk-feature-custom-settings)
- [4mplelab/zmk-feature-web-firmware-updater](https://github.com/4mplelab/zmk-feature-web-firmware-updater)（ブラウザからの FW 更新。更新ページ: https://4mplelab.github.io/zmk-feature-web-firmware-updater/ ）

自前モジュールだけは west 管理外なので、`ZMK_EXTRA_MODULES` に
リポジトリ内のパスを明示して渡す。

### ZBook（WSL）でのビルド手順

前提: ZMK v0.4 系 west ツリー（`~/zmk-dev/v0.4`）と Zephyr SDK が
使えること。

```sh
cd ~/zmk-dev/v0.4/projects
git clone -b rip-mykeebstudio https://github.com/koorayworks/zmk-config-nickeyTPS43.git nickeyTPS43-rip
cd nickeyTPS43-rip
west init -l config
west update
# ローカルパッチを適用（下記）
git -C modules/zmk-module-runtime-input-processor apply \
  "$PWD/patches/zmk-module-runtime-input-processor-local.patch"
git -C modules/zmk-feature-web-firmware-updater apply \
  "$PWD/patches/zmk-feature-web-firmware-updater-usb-window-only.patch"
```

外部モジュールは `config/west.yml` で、実機確認済みビルドツリーの
コミットに固定してある（2026-12-26 固定）。再現性のため
`west update` のたびに同じ revision が取得される。

`patches/zmk-module-runtime-input-processor-local.patch` は、
cormoran/zmk-module-runtime-input-processor の `CMakeLists.txt` へ
nanopb の import パス（モジュール内 `proto/` と ZMK studio messages の
`proto/zmk`）を追加するローカルパッチ。v0.4 系ツリーで studio proto の
import を解決するために必要で、上流には入っていない。
`west update` でモジュールが再取得されると消えるため、
更新のたびに上記コマンドで再適用すること（既に適用済みの場合は
`git apply` がエラーになるが、そのままでよい）。

`patches/zmk-feature-web-firmware-updater-usb-window-only.patch` は、
4mplelab/zmk-feature-web-firmware-updater の `Kconfig` の依存を緩める
ローカルパッチ。上流の依存は Studio RPC（central のみ）か split relay
（cormoran fork のみ）を要求するため、公式 ZMK の peripheral（左手）では
updater が有効化できない。USB 窓口（zfu1）の chosen がある場合も
許可するよう 1 行追加する。左手は USB 直結時のみ Web 更新でき、
右（central）経由では更新できない。こちらも `west update` のたびに
再適用すること。

右（central、MyKeebStudio 対応）:

```sh
west build -s zmk/app -b xelbo -d build-r -S studio-rpc-usb-uart -- \
  -DSHIELD=nickey_tps43_r \
  -DZMK_CONFIG=$PWD/config \
  -DZMK_EXTRA_MODULES="$PWD/modules/zmk-component-xelbo;$PWD/modules/zmk_driver_azoteq;$PWD/modules/zmk-feature-non-lipo-battery-management;$PWD/modules/zmk-studio-custom-rpc;$PWD/modules/zmk-module-runtime-input-processor;$PWD/modules/zmk-feature-custom-settings;$PWD/modules/zmk-feature-web-firmware-updater;$PWD/modules/zmk-nickey-boot;$PWD/modules/zmk-tps43-windows-tap-drag" \
  -DNANOPB_GENERATE_CPP_APPEND_PATH=TRUE
```

左（peripheral、Web FW updater の USB 窓口 snippet 付き）:

```sh
west build -s zmk/app -b xelbo -d build-l -S web-firmware-updater-usb -- \
  -DSHIELD=nickey_tps43_l \
  -DZMK_CONFIG=$PWD/config \
  -DZMK_EXTRA_MODULES="$PWD/modules/zmk-component-xelbo;$PWD/modules/zmk_driver_azoteq;$PWD/modules/zmk-feature-non-lipo-battery-management;$PWD/modules/zmk-studio-custom-rpc;$PWD/modules/zmk-module-runtime-input-processor;$PWD/modules/zmk-feature-custom-settings;$PWD/modules/zmk-feature-web-firmware-updater;$PWD/modules/zmk-nickey-boot;$PWD/modules/zmk-tps43-windows-tap-drag" \
  -DNANOPB_GENERATE_CPP_APPEND_PATH=TRUE
```

UF2 は `build-r/zephyr/zmk.uf2` と `build-l/zephyr/zmk.uf2`。
`-DNANOPB_GENERATE_CPP_APPEND_PATH=TRUE` が無いと studio proto の
import 解決に失敗する（ZBook 実測）。
更新時は clone 内で `git pull` → `west update` → ローカルパッチ再適用
→ 再ビルド。
clone 内のファイルは直接編集せず、変更は GitHub 経由で入れる。

容量実測（2026-12-16、VM ビルド）: 右 Flash 74.69% / RAM 83.59%、
左 Flash 48.02% / RAM 29.30%。

## 状態

- 右 TPS43 動作確認済み（2026-12-15、通常版）
- 左 TPS43 の実機動作と軸方向は未確認
- MyKeebStudio 対応版はビルド成功のみ。実機での接続・感度／
  rotation 調整・通知・保存は未確認（特に `--wrap` 横取り方式の
  BLE／USB 実挙動と 1024B フレーム上限）
- オーバーレイ装着後の感度調整は未実施
  （`sensitivity` はカーソル移動量スケーリングで検出閾値ではない）
