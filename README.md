# procvisor

プロセスだけを VM で動かします。
Intel VT-x の EPT を使って、プログラムのコードを、実行はできるが読めない状態 (execute-only memory) にもできます。

既存のプログラムに `pv-run` を付けて起動するだけで、再コンパイルは要りません。
子プロセスやスレッドも、VM の中で動きます。

## 使い方

Intel VT-x と EPT が使えるマシンと、root 権限が必要です。
動作は、EC2 上の Ubuntu 24.04 (カーネル 7.0) でしか確認していません。
カーネルごと止まることもあるので、止まっても困らないマシンで試してください。

まず、ビルドしてカーネルモジュールを読み込みます。
本物の KVM とは同時に使えないので、先に外しておきます。

```sh
make -C kmod && make -C tools && make -C runtime
sudo modprobe -r kvm_intel kvm
sudo insmod kmod/kvm-intel.ko
sudo tools/pvctl on
```

あとは、動かしたいコマンドの前に `pv-run` を付けるだけです。
`--xom=enforce` も付けると、コードを読めなくなります。

```sh
sudo runtime/pv-run ls -l
sudo runtime/pv-run --xom=enforce ls -l
```

自分のコードを読むプログラムは、`--xom=enforce` では動きません。
代わりに `--xom=log` を付けると、止めずに記録だけするので、どこで読んでいるかを `sudo tools/pvctl xomlog` で調べられます。

## テスト

テストは `tests/` にあり、nested virtualization が使える EC2 のインスタンスで動かしています。
インスタンスの起動、テストの実行、削除は `dev.sh` で行います。

```sh
scripts/ec2/dev.sh up
scripts/ec2/dev.sh run m2
scripts/ec2/dev.sh down
```

`down` を忘れても 2 時間で消えますが、残っていないかは `scripts/ec2/sweep.sh` で確認できます。

## 詳しい説明

仕組みはブログに書きました。

[1 つのプロセスだけを VM で動かし、execute-only memory を実現するハイパーバイザー](https://blog.konoui.dev/post/procvisor/)

開発中の設計メモは [docs/DESIGN.md](docs/DESIGN.md) にあります。

## ライセンス

GPL-2.0 です。
