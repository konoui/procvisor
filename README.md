# procvisor

Dune のような「プロセス単位の薄いハイパーバイザ」をフルスクラッチで作るリポジトリ。
最初の目標は、Readactor 型の **execute-only memory (XoM)** を、対象プロセスだけに EPT で強制すること。

- 対象: Intel VT-x (VMX + EPT)。AMD (SVM/NPT) は execute-only を表現できないため対象外。
- 実行環境: EC2 の nested virtualization 対応インスタンス (c7i-flex.large など) 上の Ubuntu 24.04。
- 開発: macOS で編集し、EC2 上でビルド・実行する。カーネルモジュールは macOS ではビルドできない。

設計とマイルストーンは [docs/DESIGN.md](docs/DESIGN.md)。

## 構成

```
kmod/          カーネルモジュール (C)
  pv_probe.c   M0: VMX/EPT 機能の確認 (execute-only が使えるか)
scripts/ec2/   EC2 の起動・転送・確認スクリプト
docs/          設計
```

## M0: EC2 で execute-only が使えるか確かめる

```sh
export PV_KEY_NAME=... PV_SG_ID=... PV_SUBNET_ID=...   # PV_SPOT=1 でスポット
scripts/ec2/launch.sh                                  # インスタンス ID が出る
# cloud-init の完了を待ってから
scripts/ec2/probe.sh ubuntu@<public-dns>
```

出力の `execute_only=yes` と `verdict: OK` を確認する。
`CR4.VMXE already set` が 0 でない場合は KVM が VMX を握っているので、`kvm_intel` を外す
(user-data でブラックリスト済み)。

使わないときはインスタンスを止めること: `aws ec2 stop-instances --instance-ids <id>`
