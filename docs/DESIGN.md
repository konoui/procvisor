# procvisor 設計メモ

## 目的

1 つの Linux プロセスだけを VMX non-root で動かし、そのプロセス専用の EPT で
コードページを execute-only にする (Readactor 型 XoM)。ホストの他のプロセスには影響させない。

## 全体像 (Dune 方式、M4 時点)

```
対象プロセス
  [guest CPL0] アプリのコード + libc (VA はプロセスと同じ)
      SYSCALL -> #UD (EFER.SCE=0) -> VM exit
  [host ring 3] libpv (tools/libpv.c): syscall を代わりに実行して RUN に戻る
-------------------------------------------- ioctl(PV_IOC_RUN)
pv.ko = kvm-intel.ko (host, VMX root)
  per-CPU VMXON、vCPU ごとの VMCS / EPT / VPID / FPU 状態
  guest ページテーブル: モジュールが作る静的な表 (1 GiB ページ)。guest からは見えない
  EPT: 空で始め、EPT violation でマップ (VMA の権限どおり)。ページは pin せず mmu_notifier で追従
Linux カーネル (そのまま)
```

### M3 で決めたこと

| 項目 | 決定 | 理由 |
|---|---|---|
| guest ページテーブル | モジュールが静的に作る (VA → GPA を 1 GiB ページで固定)。表は EPT 経由でのみ見え、guest の VA 空間には置かない | ランタイム側でミラーする必要がなく、guest が書き換えられない。保護は EPT だけで行う |
| GPA の割り当て | MAXPHYADDR=46 なので VA(47bit) をそのまま GPA にできない。512 GiB 単位のスロット 127 個を vCPU 作成時に配置 (低位 4TiB、バイナリ+ヒープ、スタック、mmap 領域を下へ) | Ubuntu は ASLR の幅が広く (PIE が 0x64.. など)、固定の窓では外れた |
| syscall | guest は EFER.SCE=0。SYSCALL は #UD で exit し、RUN が user に戻る。libpv が実行して再入 | sys_call_table に触れない。シグナルや exit も素直に動く |
| arch_prctl(FS/GS) | libpv がエミュレート (guest の FS/GS base だけ変える) | ホスト側スレッドの TLS を壊さない |
| fork/clone | -ENOSYS | M3 ではスレッド/子プロセス非対応 |
| CPU 移動 | VMCS は最後に動いた CPU に残す。別 CPU で動くときは旧 CPU で VMCLEAR (IPI) | KVM と同じ。CPU ごとに active な VMCS の一覧を持ち、offline / VMXOFF 時に VMCLEAR |
| TLB | VMXON 直後に INVEPT/INVVPID (global)。EPT の差し替え時は、その EPTP を使った CPU に次回 entry 前に INVEPT。破棄時は IPI で INVEPT | 解放したページへの古い変換を残さない |
| FPU | `fpu_alloc_guest_fpstate` / `fpu_swap_kvm_fpstate` / `switch_fpu_return` (KVM 用 export) | guest のベクタレジスタ状態をホスト側の C コードから守る |
| VM exit で壊れるホスト状態 | GDT limit、DS/ES、DEBUGCTL、TSS limit、KERNEL_GS_BASE (guest の SWAPGS)、PKRU を RUN の終わりに戻す | |
| guest の特権命令 | CR/MSR/IO/HLT/INVLPG/LGDT/WBINVD/MOV DR/CR8 などはすべて exit させ PV_EXIT_UNHANDLED | CPL0 で動かすので、ホストに影響する操作は全部止める |

### M3 時点の制約

- スレッド、fork 非対応。シグナルハンドラはホスト側 (guest 外) で動く。
- 選ばれたスロットの外の VA は #PF。

### M4 で決めたこと (EPT の同期、KVM と同じ手順)

| 項目 | 決定 | 理由 |
|---|---|---|
| ページの参照 | EPT の leaf は参照を持たない (pin しない) | COW、ページ回収、THP の collapse を妨げない |
| 無効化 | `invalidate_range_start` で範囲の leaf を消し、その EPTP を使った CPU に INVEPT の IPI を送り、完了を待ってから戻る | カーネルがページを変更・解放する前に、古い変換をなくす |
| フォールトとの競合 | ページを調べる前に `mmu_seq` を読み、`mmu_lock` の中で再確認する。無効化が進行中か完了済みなら何も入れずに guest を再実行 | 調べた後に解放されたページを入れない |
| entry との競合 | entry 側は `ept_used` を立ててからバリア、無効化側は leaf を消してからバリア | IPI が届くか、新しい EPT を見るかのどちらかになる |
| 書き込み権 | 書き込みとして調べたページ、またはホスト側で既に書き込み可能なページだけ W を付ける | COW とファイルの dirty 管理を壊さない |
| VM_PFNMAP | `follow_pfnmap_start` で PFN を取る。RAM は WB、それ以外は UC | vDSO (vvar) が guest 内で動き、`clock_gettime` に syscall が要らない |
| PV_IOC_FLUSH | デバッグ用に残す。libpv は使わない | |

`tests/m4.sh` の競合テストは、INVEPT を外したモジュールと、再確認を外したモジュールの両方で
失敗することを確認済み (検査として効いている)。

制約: EPT は 4 KiB 単位のみ。ホスト側が THP でも 1 ページずつフォールトする (nested で約 10 µs/ページ)。

## マイルストーン

| # | 内容 | 完了条件 |
|---|---|---|
| M0 | 機能確認 (`pv_probe`) | EC2 で `execute_only=yes` |
| M1 | per-CPU の VMXON/VMXOFF | 全 CPU で ON/OFF を繰り返しても落ちない |
| M2 | 自プロセスを VM に入れて戻る | ioctl で VM entry し、VMCALL で戻る |
| M3 | syscall 中継 | guest から `write(1, ...)` が出力される (済) |
| M4 | EPT の遅延作成と mmu_notifier | malloc / mmap / munmap を繰り返すテストが通る (済) |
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

## カーネル 7.0 での制約と回避 (ハック)

`cr4_update_irqsoff()` / `cr4_read_shadow()` / `cpu_emergency_{,un}register_virt_callback()` は
`module:kvm,kvm-amd,kvm-intel` 限定の export になっている。CR4 の shadow を更新せずに VMXE を立てると、
後でカーネルが shadow から CR4 を書き戻した時点で VMX 動作中に VMXE が落ち #GP になるため、生の
`mov cr4` は使えない。

そこで pv.ko を **`kvm-intel` というモジュール名でビルド**する (`kmod/Makefile` の `PV_MODNAME`)。
制限はモジュール名だけで判定されるので通る。本物の kvm_intel とは同時に読み込めない。
将来きれいにするなら、export を広げた独自カーネルか、KVM 改造案に移る。
標準 KVM (7.0) のメモリ属性は `PRIVATE` のみで、execute-only は指定できないことも確認済み。

## 未決事項

- XoM 範囲の決め方: 起動時に `PT_LOAD` (PF_X) を列挙 + mmap/mprotect の中継時に更新、で始める。
- 違反時の扱い: まずはログのみ、次にプロセス停止。
