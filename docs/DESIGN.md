# procvisor 設計メモ

## 目的

1 つの Linux プロセスだけを VMX non-root で動かし、そのプロセス専用の EPT で
コードページを execute-only にする (Readactor 型 XoM)。ホストの他のプロセスには影響させない。

## 全体像 (Dune 方式)

```
対象プロセス (guest CPL0)
  アプリ + libc
  runtime (libdune 相当): guest ページテーブル, IDT, syscall -> VMCALL 中継
-------------------------------------------- VM entry / VM exit
pv.ko (host, VMX root)
  per-CPU VMXON, プロセスごとの VMCS と EPT
  EPT: GPA -> HPA を遅延作成 (EPT violation で get_user_pages)、mmu_notifier で同期
  XoM: 登録された範囲の EPT エントリを X のみにする
Linux カーネル (そのまま。syscall はホストが同じタスクとして処理)
```

## マイルストーン

| # | 内容 | 完了条件 |
|---|---|---|
| M0 | 機能確認 (`pv_probe`) | EC2 で `execute_only=yes` |
| M1 | per-CPU の VMXON/VMXOFF | 全 CPU で ON/OFF を繰り返しても落ちない |
| M2 | 自プロセスを VM に入れて戻る | ioctl で VM entry し、VMCALL で戻る |
| M3 | syscall 中継 | guest から `write(1, ...)` が出力される |
| M4 | EPT の遅延作成と mmu_notifier | malloc / mmap / munmap を繰り返すテストが通る |
| M5 | XoM | コード読み出しで違反を検出、通常実行は継続 |
| M6 | 評価 | JIT-ROP 風 PoC を止める。nested 上なので性能は参考値 |

## ksm から引き継ぐ教訓 (最初から守る)

- IPI / VMX root でメモリを確保しない。VMXON 領域・VMCS・EPT ページはプロセスコンテキストで事前確保する。
- VMXON 後の失敗経路では必ず VMXOFF してから CR4.VMXE を落とす。
- 一部の CPU だけ成功した状態を残さない (失敗したら全 CPU を戻す)。
- `System.map` 由来の固定アドレスや syscall テーブル書き換えを使わない (KASLR, 6.9+ の syscall 分岐, IBT)。
- guest CR3 の bit 63 (PCID NOFLUSH) を VMCS にそのまま書かない。
- ホストの CET (S_CET, SSP) と PKRU, XSAVE 状態を VM entry/exit で正しく扱う。
- kvm_intel と VMXON を取り合わない (開発機ではブラックリスト)。

## 未決事項

- guest のページテーブル: runtime がホストの配置をミラーする (Dune 方式) か、別の方法か。M2 で決める。
- XoM 範囲の決め方: 起動時に `PT_LOAD` (PF_X) を列挙 + mmap/mprotect の中継時に更新、で始める。
- 違反時の扱い: まずはログのみ、次にプロセス停止。
