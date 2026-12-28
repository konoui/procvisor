# procvisor

Dune のような「プロセス単位の薄いハイパーバイザ」をフルスクラッチで作るリポジトリ。
最初の目標は、Readactor 型の **execute-only memory (XoM)** を、対象プロセスだけに EPT で強制すること。

- 対象: Intel VT-x (VMX + EPT)。AMD (SVM/NPT) は execute-only を表現できないため対象外。
- 実行環境: EC2 の nested virtualization 対応インスタンス (既定 c7i-flex.large、Ubuntu 24.04)。
- 開発: macOS で編集し、EC2 の使い捨てインスタンスでビルド・実行する。

仕組みの説明 (図つき) は [docs/SPEC.md](docs/SPEC.md)、設計の経緯とマイルストーンは [docs/DESIGN.md](docs/DESIGN.md)。

## 構成

```
kmod/          カーネルモジュール
  pv_probe.c   M0: VMX/EPT 機能の確認
  pv_*.c       pv.ko 本体 (/dev/procvisor)
runtime/       pv-run: 対象プログラムを VM 内で起動するローダー
demo/          脆弱なプログラムと攻撃スクリプト (並べ替え + XoM の実演)
tools/pvctl.c  /dev/procvisor の操作
tests/mN.sh    各マイルストーンのテスト (インスタンス上で root で実行)
scripts/ec2/   使い捨てインスタンスでのテスト実行と後始末
```

## 使い方 (x86 の対象マシン上、root)

```sh
make -C kmod && make -C tools && make -C runtime
insmod kmod/kvm-intel.ko && tools/pvctl on
runtime/pv-run /bin/ls -l
```

fork / exec した子、シグナルハンドラ、スレッドも VM 内で動く。

## テストの実行

EC2 に開発用のインスタンスを 1 台起動し、SSH でテストを流す。

```sh
export AWS_PROFILE=prod
scripts/ec2/dev.sh up          # 起動 (SG は自分の IPv4/32 のみ、Instance Connect で鍵登録なし)
scripts/ec2/dev.sh run m2      # ソース同期 → tests/m2.sh 実行 (.logs/dev-*.log に保存)
scripts/ec2/dev.sh status      # 自動電源断までの残り時間
scripts/ec2/dev.sh extend 60   # 期限を「今から 60 分」に変更 (最大 480)
scripts/ec2/dev.sh down        # 終了、SG とアラームを削除、sweep で確認
scripts/ec2/sweep.sh           # 残骸の確認 (--yes で削除)
```

ハング時: `console` (シリアルコンソール)、`nmi` (固まったカーネルに panic させる)、
`reboot`、panic 後の再起動を待つ `wait`、前回起動のカーネルログ `lastlog`。

## インスタンスを必ず止める仕組み

カーネルモジュールでカーネルが固まると、インスタンス内のタイマーは動かない。
そのため外側からも止める。どの層も、ほかの層が動かなくても働く。

| 層 | 仕組み | 効く場面 |
|---|---|---|
| 1 | `dev.sh down` で terminate し、`terminated` まで待つ | 正常終了 |
| 2 | インスタンス内のタイマー: 期限 (既定 120 分) か、SSH 無接続 30 分で電源断 (= terminate)。再起動後も有効 | `down` を忘れた場合、Mac 側が落ちた場合 |
| 3 | CloudWatch アラーム: インスタンスステータスチェック失敗が 5 分続いたら terminate | カーネルが応答しない場合 |

ルートボリュームは gp3 8 GiB、DeleteOnTermination。何かあっても `sweep.sh --yes` で一掃できる。

## ハングしたときのデバッグ

カーネルが固まると dmesg は読めないので、**シリアルコンソールに出たものがすべて**になる。

1. `dmesg -n 8` で pr_info 以上をすべてリアルタイムにシリアルへ出している。
   モジュール側は要所で `pr_info` を出し、テストは `PV_STEP <name>` でどこまで進んだかを出す。
2. panic まで行けば、oops / lockup の backtrace がコンソールに残る。5 秒後に再起動するので、
   `dev.sh wait` の後に `dev.sh lastlog` で前回起動のカーネルログも読める。
3. 完全に固まった場合は、`dev.sh nmi` で NMI を送る。
   `kernel.unknown_nmi_panic=1` なので、NMI を受けられる CPU があれば panic して backtrace が出る。
4. 保存したコンソールログ (`.logs/`) で、最後の `PV_STEP` と直前のカーネルメッセージを見る。
5. それでも足りない場合の次の手段: EC2 Serial Console での対話操作 (アカウント設定が必要)、kdump。

## ライセンス

GPL-2.0 ([LICENSE](LICENSE))。
