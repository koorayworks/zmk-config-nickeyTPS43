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

## 状態

- 右 TPS43 動作確認済み（2026-12-15）
- 左 TPS43 の実機動作と軸方向は未確認
- オーバーレイ装着後の感度調整は未実施
  （`sensitivity` はカーソル移動量スケーリングで検出閾値ではない）
