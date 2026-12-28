# procvisor

1 つのプロセスだけを VM (Intel VT-x) の中で動かす、小さなハイパーバイザー。
EPT を使って、実行はできるが読めないメモリ (execute-only memory) を作れる。趣味で作っている。

仕組みはブログに書いた: https://blog.konoui.dev/post/procvisor/
設計のメモは [docs/DESIGN.md](docs/DESIGN.md) にある。

## 使い方

Intel VT-x と EPT が使えるマシンと root 権限が必要。
動作を確認したのは、EC2 上の Ubuntu 24.04 (カーネル 7.0) だけ。
カーネルごと止まることもあるので、止まっても困らないマシンで試すこと。

```sh
make -C kmod && make -C tools && make -C runtime
sudo modprobe -r kvm_intel kvm      # 本物の KVM とは同時に使えない
sudo insmod kmod/kvm-intel.ko
sudo tools/pvctl on
sudo runtime/pv-run ls -l
sudo runtime/pv-run --xom=enforce ls -l
```

`--xom=enforce` にするとコードを読めなくなる。`--xom=log` は、読んだことを記録するだけで止めない
(`sudo tools/pvctl xomlog` で見る)。

## ディレクトリ

- `kmod/`: カーネルモジュール
- `runtime/`: プログラムを VM の中で起動する `pv-run`
- `tools/`: モジュールを操作する `pvctl` と、テスト用のプログラム
- `demo/`: わざと脆弱にしたサーバーと、それを攻撃するスクリプト
- `tests/`: テスト (対象のマシンで root で動かす)
- `scripts/ec2/`: EC2 でテストするためのスクリプト

## テスト

nested virtualization が使える EC2 のインスタンスで動かしている。

```sh
scripts/ec2/dev.sh up         # 起動
scripts/ec2/dev.sh run m2     # tests/m2.sh を実行
scripts/ec2/dev.sh down       # 削除
```

`down` を忘れても 2 時間で消えるが、残っていないかは `scripts/ec2/sweep.sh` で確認できる。
カーネルが固まったときの調べ方は、`dev.sh` の先頭のコメントに書いてある。

## ライセンス

GPL-2.0
