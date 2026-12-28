# procvisor 設計メモ

コードを読むとき、直すときのためのメモ。仕組みの説明は
[ブログ](https://blog.konoui.dev/post/procvisor/) にあるので、ここには決めたことと理由、制約を書く。

## 目的と範囲

1 つのプロセスだけを VMX non-root で動かし、そのプロセス専用の EPT でコードを execute-only にする (XoM)。
ホストの他のプロセスには影響させない。

- 守るのは、脆弱性があるかもしれない普通のプログラム。悪意のあるプログラムを閉じ込めるサンドボックスではない。
- 正しく動かせない操作や、VM の外で動き出す経路は、黙って通さずに拒否する。

## 構成

```
対象プロセス
  [guest ring 3] アプリと libc (仮想アドレスは VM の外と同じ)
      SYSCALL -> #UD (EFER.SCE=0) -> VM exit
  [host ring 3]  中継ループ (runtime/start.S、1 ページ、mseal 済み)
-------------------------------------------- ioctl(PV_IOC_RESUME)
pv.ko (ファイル名は kvm-intel.ko)
  CPU ごと      : VMXON、動かした VMCS の一覧
  pv_vm         : プロセス (mm) ごと。EPT、guest のページテーブル、XoM の範囲、シグナルハンドラ
  pv_vcpu       : スレッドごと。VMCS、レジスタ、FPU の状態、シグナルマスク
Linux (変更なし)
```

| ファイル | 内容 |
|---|---|
| `kmod/pv_vmx.c`, `pv_vmcs.c` | VMXON/VMXOFF、VMCS の移動、INVEPT、VMCS の共通の設定 |
| `kmod/pv_vm.c`, `pv_ept.c` | アドレスの対応付け、EPT、mmu_notifier、XoM の範囲 |
| `kmod/pv_vcpu.c`, `pv_vmenter.S` | VM entry と exit、レジスタ、例外 |
| `kmod/pv_relay.c` | システムコールごとの扱い |
| `kmod/pv_proc.c` | fork、スレッド、exec、`/proc/<pid>/mem` の拒否 |
| `kmod/pv_signal.c` | シグナル |
| `kmod/pv_xom.c` | `--xom=log` の記録 |
| `kmod/pv_loop.h` | モジュールと中継ループの間の約束 (オフセット、レジスタ) |
| `runtime/` | `pv-run`。`load.c` は ELF の読み込み、`shuffle.c` は関数の並べ替え |
| `kmod/pv_testrun.c`, `tools/libpv.c` | テスト用 |

fd は `/dev/procvisor` → VM (`PV_IOC_CREATE_VM`) → vCPU (`PV_IOC_CREATE_VCPU`) の順に作る。
vCPU が VM の参照を持つので、VM の fd は先に閉じてよい。どちらも、作ったプロセスと同じ mm からしか使えない。

vCPU の動かし方は 2 つある。`pv-run` は `PV_IOC_START` と `PV_IOC_RESUME` を使い、レジスタと
システムコールの方針をモジュールが持つ。`PV_IOC_RUN` はどちらも呼び出し側に任せるもので、
`libpv` を使うテスト (`m3`、`m4`、`smp`) だけが使う。

## VM の中

- アプリは guest ring 3 で動かし、guest ring 0 には何も置かない。特権命令は VM の外と同じく #GP になるので、
  モジュール側の止め忘れが穴になりにくい。GDT、IDT、TSS も guest のメモリにはない。
- TR limit は 0 にする。残すと、ring 3 の I/O 命令が、アドレス 0 付近のプロセスのメモリを TSS として読む。
- guest の FS/GS ベースは `WRFSBASE` / `WRGSBASE` で exit なしに変わる。VM exit のたびに読むと、nested では
  その分だけ exit が増えるので、使う直前 (fork、`arch_prctl` での取得など) に VMCS から読む。
- ベクタレジスタは `fpu_swap_kvm_fpstate()` で切り替える。
- VM exit で壊れるホストの状態 (GDT limit、DS/ES、DEBUGCTL、TSS limit、PKRU) は、ユーザー空間に戻る前に直す。
- VMCS は最後に動いた CPU に残す。別の CPU で動かすときは、先に元の CPU で VMCLEAR する。

## メモリ

### アドレスの対応付け

検証した CPU の GPA は 46 bit で、47 bit の仮想アドレスをそのまま GPA にはできない。
仮想アドレスを 512 GiB ごとの区画に分け、VM を作るときに最大 127 個を選んで GPA に詰める。

選ぶ順番は、低位 4 TiB、プログラムとヒープ、最初のスタック、`mmap_base` から下。
選ばなかった区画に触れると #PF になり、アプリには `SIGSEGV` が届く。

guest のページテーブルは、モジュールが 1 GiB ページで一度だけ作る。アプリの仮想アドレスには現れないので、
書き換えられない。権限はすべて EPT で決める。

### EPT と Linux の同期

EPT は空から始め、EPT violation のたびに 4 KiB ずつ、VMA の権限に合わせて載せる。
ページは pin せず、mmu_notifier で追従する。手順は KVM と同じ。

| 場面 | 決めたこと | 理由 |
|---|---|---|
| 無効化 | `invalidate_range_start` で leaf を消し、`mmu_lock` を持ったまま、INVEPT の IPI の完了を待つ | ロックの外で待つと、範囲の重なる別の無効化が「もう消えている」と見て、INVEPT が終わる前に戻ってしまう |
| フォールトとの競合 | ページを調べる前に `mmu_seq` を読み、`mmu_lock` の中で確かめ直す。変わっていれば、載せずに guest を再実行する | 調べた後に解放されたページを載せない |
| VM entry との競合 | entry 側は `ept_used` を立ててから、無効化側は leaf を消してからバリアを置く | IPI が届くか、新しい EPT を見るかのどちらかになる |
| 書き込み権 | 書き込みとして調べたページか、Linux が既に書き込み可能にしているページにだけ付ける | COW を壊さない |
| 権限だけが増える差し替え | フォールトした vCPU だけが INVEPT する | 他の CPU は、余分に 1 回フォールトするだけで済む |
| `VM_PFNMAP` | `follow_pfnmap_start()` で PFN を取る。RAM は WB、それ以外は UC | XoM が無効なら、vDSO が VM の中で動く |

`tests/m4.sh` の競合テストは、INVEPT を外した場合と `mmu_seq` の確認を外した場合の両方で、失敗することを確かめてある。

## システムコールの中継

`pv-run` はアプリを読み込み、中継ループを 1 ページにコピーして封印し、残りの自分を munmap して消える。
中継ループは、`PV_IOC_RESUME` と、モジュールがレジスタに置いたシステムコールを、交互に呼ぶ。

- 中継ループはスタックも変数も使わず、rsp は 0。アプリが書けるメモリに状態を置かない。
- ページは読み取りと実行だけで、`mseal` してある。`mprotect`、`munmap`、`mremap`、上書きの `mmap` は Linux が拒否する。
- そのため、システムコールのポインタ引数は検査しない。Linux がページの権限に従って書く限り、中継ループは変わらない。
- 権限を無視して書けるもの (`ptrace`、`/proc/<pid>/mem`) は拒否する。

以前は、中継する側を保護キー (PKU) で守っていた。PKU に頼らずに済むよう、今の形に作り直した。

そのまま中継しないものは次のとおり。

| 対象 | 扱い | 理由 |
|---|---|---|
| `fork`、`clone`、`execve` | 中継し、続きを VM に入れる (後述) | そのままでは VM の外で動く |
| `clone3` | ENOSYS | glibc は `clone` を使い直す |
| スレッドでも fork でもない共有 (`CLONE_FILES` だけなど) | ENOSYS | 対応していない |
| シグナル関係、`ppoll` などのマスク | モジュールが処理する (後述) | そのままでは VM の外で動く |
| `io_pgetevents` のマスク | ENOSYS | 対応していない |
| `arch_prctl` | モジュールが guest の FS/GS ベースだけを変える | ホスト側のスレッドに効いてしまう |
| `prctl` の `PR_SET_MM`、`PR_SET_SYSCALL_USER_DISPATCH` | EINVAL | 中継ループに影響する |
| `ptrace`、`io_uring` | ENOSYS | 権限を無視して書ける、または `open` を見張れない |
| `/proc/<pid>/mem` を開く | EACCES | 同上。`mem_open()` を kprobe で止めるので、リンクや bind mount を通しても同じ |
| 他のプロセスへの `process_vm_readv` / `writev` | EPERM | VM に入る前の `pv-run` を書き換えられる |
| procvisor の ioctl、vCPU の fd の操作 | ENOTTY / EBADF | 自前の VM を作られる、vCPU を失う |
| `rseq`、`userfaultfd`、`pkey_*`、`modify_ldt`、`map_shadow_stack` | ENOSYS | VM の中では正しく動かない |
| x32 ABI | ENOSYS | 対応していない |

XoM が有効なときは、次も加わる。

| 対象 | 扱い | 理由 |
|---|---|---|
| `mmap`、`mprotect`、`munmap`、`mremap`、`shmat`、fork | プロセスごとに 1 つずつ実行する | 実行してから範囲を記録するまでの間に、別のスレッドが割り込むとずれる |
| `mmap`、`mprotect` で実行可能かつ書き込み不可 | 権限を `PROT_NONE` に書き換える | XoM の節を参照 |
| コードとデータにまたがる `mremap` | EFAULT | Linux 6.17 から、複数のマッピングをまとめて動かせる |
| `shmat` の `SHM_EXEC`、`SHM_REMAP` | EINVAL | 範囲を記録していない |

## fork、スレッド、exec

**fork**: 中継する直前に、レジスタ、FPU、XoM の範囲、シグナルの状態を控える。子は中継ループの中で生まれ、
最初の `PV_IOC_RESUME` で mm が違うことから子と分かるので、自分の VM と vCPU を作る。
どの控えを使うかは中継ループの r12 で渡す。ホスト側のレジスタなので、アプリからは変えられない。

**スレッド**: 流れは fork と同じだが、mm が同じなので VM と vCPU の fd は共有し、vCPU だけを作る。
どのスレッドの vCPU かは、モジュールが pid で引く。

**exec**: 全プロセスの exec で最初に呼ばれる binfmt ハンドラを登録し、VM の中のプロセスの exec だけを
`pv-run --exec` に差し替える。PID は変わらず、`#!` のスクリプトも動く。XoM の設定とシグナルマスクは引き継ぐ。

制約:

- `vfork` と `posix_spawn` はメモリを共有せず、コピーで代用する。親は待つ。exec の失敗は、`posix_spawn` の
  戻り値ではなく終了コード 127 で分かる。
- `--shuffle` は exec 先に引き継がない。setuid は効かない。32 bit のプログラムは EACCES になる。
- root でなくなったプロセスは exec できない (`/dev/procvisor` を開けない)。
- `CLONE_FS` のスレッド作成は、別のスレッドの exec 中に EAGAIN になる。VM の外でも同じだが、
  vCPU を作る分だけ遅いので起きやすい。

## シグナル

Linux にハンドラを呼ばせると、ハンドラが VM の外で動き、中継ループのレジスタがアプリの書けるメモリに保存される。
そこで、ホスト側のスレッドでは、ほぼすべてのシグナルを常にブロックする。ハンドラのあるものだけにすると、
登録したときに他のスレッドのマスクを直せない。

1. 到着は signalfd と同じ通知 (`sighand->signalfd_wqh`) で知る。
2. `task_work_add(TWA_SIGNAL)` で、スレッドをシステムコールや VM から抜けさせる。
3. ユーザー空間に戻る直前に、中継ループの位置を見る。まだ呼んでいないシステムコールは取り消し、
   中断されたものは、EINTR を返すか再実行するかをモジュールが決める。
4. シグナルを取り出し、guest のレジスタだけを guest のスタックに保存して、VM の中でハンドラを始める。

- `rt_sigreturn` も guest のレジスタしか変えないので、フレームを偽造しても VM の外には出られない。
- ハンドラのないシグナルは、そのシグナルだけブロックを外し、終了や停止を Linux に任せる。
- `SIGTTIN` と `SIGTTOU` は、端末のコードがブロックの状態を見るので、ハンドラがなければブロックしない。
- Linux がハンドラを呼ぼうとしても、中継ループの rsp は 0 なので、プロセスが終了するだけで済む。
- フォールト時の `si_code` は一部簡略にしている。

## XoM

`pv-run --xom=off|log|enforce` で選ぶ。既定は `off`。

| 読む側 | 防ぎ方 |
|---|---|
| アプリの命令 | EPT を実行だけにする |
| 代わりに読む Linux (`write(fd, code, n)` など) | ホスト側のマッピングを `PROT_NONE` にする。EFAULT になる |

EPT に載せるページは、モジュールが `FOLL_FORCE` を付けて `get_user_pages()` でもらう。
範囲は `pv_vm.xo` に記録する。最初は `pv-run` が渡し、その後は中継するシステムコールから更新する。

- `enforce`: 読むとプロセスを終了させる。生き残ると何度でも試せるので、`SIGSEGV` のハンドラは呼ばない。
- `log`: Monitor Trap Flag で 1 命令だけ読ませ、`pvctl xomlog` で一覧にする。
- XoM が有効なら、読めるコードは実行させない (書き込みと実行を両方許した領域を除く)。
  vDSO と中継ループは読めるが、VM の中では動かせない。
  `pv-run` が auxv から vDSO を外すので、時刻の取得は普通のシステムコールになる。

守れないもの:

- コードの中身は、同じファイルを開けば読める。効果があるのは、メモリ上の配置がファイルと違う場合。
- 書き込みと実行を両方許した領域は対象外で、読める。
- 関数ポインタや戻りアドレスなど、データの中にあるコードのアドレスは読める。

約 50 種類のプログラムを調べたところ (Ubuntu 24.04、2026-12-14)、自分のコードを読むのは `libcrypto.so.3` だけだった。
アセンブリで書かれた暗号処理が、定数の表を `.text` に置いている。Python の `hashlib` と `ssl`、`ssh-keygen` などは、
`enforce` では動かない。

### 関数の並べ替えとデモ

`pv-run --shuffle` は、起動のたびに関数の順番を変える。コードを匿名メモリに新しい順番で写し、
関数をまたぐ参照とデータの中の関数ポインタを直す。`.symtab` と再配置情報が要るので、`demo/Makefile` の
オプションでビルドした静的 PIE にしか使えない。

`demo/attack.py` は、任意のアドレスを読み書きできる攻撃者として、データからは参照されない関数を呼び出そうとする。
100 回ずつ起動したときの成功回数 (`tests/demo.sh`、2026-12-28):

| 関数の位置の調べ方 | 対策なし | 並べ替え | XoM | 両方 |
|---|---|---|---|---|
| ファイルの中の配置から計算する | 100 | 0 | 100 | 0 |
| メモリ上のコードを自分で読む | 100 | 100 | 0 | 0 |
| `write()` で Linux に読ませる | 100 | 100 | 0 | 0 |
| データの中の関数ポインタを使う | 100 | 100 | 100 | 100 |

- 最後の行は、ポインタがデータの中にある別の関数を目標にしている。XoM では防げない。
- 計算した位置が外れても、約半分はプロセスが落ちない。同じプロセスで何度も試せる攻撃には、この数字ほど強くない。
- ROP チェーンや、データだけを書き換える攻撃は試していない。

## カーネルモジュール

- **名前**: `cr4_update_irqsoff()` や `cpu_emergency_register_virt_callback()` などは、Linux 7.0 では KVM の名前を持つ
  モジュールにしか公開されていない。生の `mov cr4` では shadow と食い違い、後で #GP になる。
  そこで `kvm-intel` という名前でビルドする (`kmod/Makefile` の `PV_MODNAME`)。
- **バージョン**: 少なくとも 6.14 より前では使えない (`exe_file_deny_write_access()`)。確認したのは 7.0 だけ。
- **VMX の ON/OFF**: 以前の実装 (ksm) の教訓から、次を守る。
  - IPI の中でメモリを確保しない。VMXON 領域、VMCS、EPT のページは先に確保する。
  - CR4.VMXE は VMXOFF の後に落とす。
  - 一部の CPU だけ ON にした状態を残さない。1 つでも失敗したら全部戻す。
  - CR4.VMXE が既に立っている CPU には触らず、EBUSY にする。
  - `System.map` の固定アドレスや、システムコールテーブルの書き換えに頼らない。

## 既知の問題

- vCPU の VMCS を、最初に使う前に VMCLEAR していない。Intel の仕様では必要。
- Linux が既に書き込み可能にしているページを EPT に載せるとき (`get_user_page_fast_only()`)、dirty の印を付けていない。
  書き込みが失われるおそれがあるが、実際に起きるかは未確認。
- スタックは自動で伸びない。`pv-run` が、最初から `RLIMIT_STACK` の大きさ (上限 64 MiB) で確保する。
- `pv-run` にスクリプト (`#!`) は直接渡せない。VM の中からの exec なら動く。
- `libcrypto` のように、コードの中のデータを読むライブラリの扱いは決めていない。
- `scripts/ec2/oneshot.sh` は、ソースが user data の上限 (16 KB) を超えたので動かない。

## テスト

`tests/` にあり、`scripts/ec2/dev.sh run <名前>` で動かす。

| 名前 | 確認すること |
|---|---|
| `m0` | CPU が必要な機能を持つか (`pv_probe`) |
| `m1` | 全 CPU で VMXON と VMXOFF を繰り返せるか |
| `m2` | 小さな guest に出入りできるか |
| `m3` | システムコール、例外、特権命令の扱い |
| `m4` | EPT と mmu_notifier、無効化との競合 |
| `smp` | 1 つの VM で複数の vCPU を同時に動かす |
| `run` | `pv-run` で動かした既存のプログラムが、普通の実行と同じ結果になるか。中継ループへの攻撃 |
| `xom` | コードの読み取りを、命令とシステムコールの両方で止められるか |
| `proc` | fork と exec。シェル、gcc、make など |
| `sig` | シグナル |
| `thr` | スレッド |
| `demo` | 並べ替えと攻撃のデモ |

## 性能

EC2 の c7i-flex.large (nested) で測った参考値。XoM は無効。

| 項目 | 普通の実行 | procvisor |
|---|---|---|
| システムコール (`getppid`) | 0.1 µs | 8.1 µs |
| fork | 0.20 ms | 2.9 ms |
| fork + exec | 0.51 ms | 5.2 ms |
| `xz -T2` | 1.21 s | 1.36 s |

XoM を有効にすると、無効の場合より最大で 3% ほど延びた (2026-12-14)。
