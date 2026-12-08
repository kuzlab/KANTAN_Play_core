# かんぷれ魔改造ブランチ：ライブアレンジ・マシン（非公式）

> **これは KANTAN Play（かんぷれ）の公式リポジトリではありません。**
> 個人がかんぷれのファームウェアを改造して遊んでいるフォークです。InstaChord株式会社とは関係がなく、内容について本家へ問い合わせないでください。
> 本家はこちら: [InstaChord/KANTAN_Play_core](https://github.com/InstaChord/KANTAN_Play_core)

*An unofficial, hobby fork of the KANTAN Play core firmware. Not affiliated with InstaChord Corp. Please don't send questions about this fork to the original project.*

---

## なにをしているか

かんぷれ（KANTAN Play core + base）のハードはそのままに、まったく別の遊び方をするファームを載せています。

**ライブアレンジ・マシン**: 画面に指で模様を描くと、それをもとにドラム、ベース、上モノのフレーズが生まれます。15個のボタンでフレーズを重ねたり抜いたりし、レバーで盛り上げたり落としたりしながら、その場で曲を組み立てていきます。

- 3段×5個のボタンがそれぞれクリップ（下段＝リズム、中段＝ベース、上段＝上モノ）。押すと次の小節の頭から鳴る／止まる
- 線の形（高さ、ギザギザ具合、密度など）から、その段に合ったフレーズを生成
- 上の4ボタンで曲調を切り替え（CHILL／JAZZ／ROCK／DANCE）。ジョグで転調、コード進行も変えられる
- 下ダイヤルでランダム性を調整。0ならクリップをそのまま繰り返し、上げると経過音、フィル、オクターブ違い、sus4や7thの解釈が混ざる
- レバーを右に倒すと盛り上げ（手数、ベースの8分連打、オクターブ上、厚いコード、フィル）、左に倒すと盛り下げ（ブレイク、曲調によってはリタルダンド）
- ボタン長押しで、そのパートのアドリブソロ
- ヘッドセットのマイクを挿すと、手拍子や声の特徴も生成に混ぜられる

設計の詳細は仕様書 [docs/livemachine/spec_kantan_play_live_machine.md](./docs/livemachine/spec_kantan_play_live_machine.md)、実装と操作の割り当ては [main/livemachine/README.md](./main/livemachine/README.md) にあります。

## 状態

**試作です。** 実機で音は出ますが、まだ挙動を詰めている途中です。気づいた問題は [Issues](https://github.com/kuzlab/KANTAN_Play_core/issues) にまとめています。

## ビルドと書き込み

```sh
pio run -e livemachine_s3            # ビルド
pio run -e livemachine_s3 -t upload  # 書き込み（CoreS3をUSBでつなぐ）
```

対象は KANTAN Play core（M5Stack CoreS3 系）と KANTAN Play base の組み合わせです。

実機なしでも、PC上で生成とシーケンサーのテストができます（MIDIファイル `lm_demo.mid` も書き出します）。

```sh
make -C tools/livemachine_host test
```

### 元のかんぷれに戻す

このファームを書き込むと、本来のかんぷれの機能は使えなくなります。戻すときは、本家の公式ブラウザ書き込みページで公式ファームを書き直してください。改造ファームの書き込みは自己責任でお願いします。

## 本家との差分

- 追加: `main/livemachine/`（ファーム本体）、`tools/livemachine_host/`（PCテスト）、`docs/livemachine/`（仕様書）
- 本家ファイルへの変更は、`KANPLAY_LIVEMACHINE` で囲った数十行と、`platformio.ini` の `livemachine_s3` 環境の追加だけです。通常のかんぷれ／Samplerのビルドには影響しません
- 本家のREADMEは [README_upstream.md](./README_upstream.md) に残しています

## ライセンス

- 元のコードの著作権は InstaChord Corp. にあり、MITライセンスです（[LICENSE](./LICENSE)）。このフォークでの追加分も同じくMITライセンスとします
- `main/kantan-music/` の KANTAN Music API は別のライセンス条件です（[main/kantan-music/LICENSE_KANTAN_MUSIC.md](./main/kantan-music/LICENSE_KANTAN_MUSIC.md)）
- 「KANTAN Play」「かんぷれ」は本家の名称です。このリポジトリは、それを改造して遊んでいることを示すためだけに名前を使っています
