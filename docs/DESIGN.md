# procvisor 設計メモ

## 目的

1 つの Linux プロセスだけを VMX non-root で動かし、そのプロセス専用の EPT で
コードページを execute-only にする (Readactor 型 XoM)。ホストの他のプロセスには影響させない。

## 守る範囲

- 対象は「正規のプログラムだが脆弱性がある」プロセス。最初から悪意のあるコードを閉じ込める
  汎用サンドボックスは目標にしない (syscall の全面的な制限が必要で、別の規模になる)。
- 対応できない経路は拒否する。VM の外で動き出す経路は、継承を実装するまで -ENOSYS (fork / exec とスレッドは実装済み)。

## 全体像 (M4 時点)

```
対象プロセス
  [guest ring 3] アプリのコード + libc (VA はプロセスと同じ)
      SYSCALL -> #UD (EFER.SCE=0) -> VM exit
  [host ring 3] libpv (tools/libpv.c): syscall を代わりに実行して RUN に戻る
-------------------------------------------- ioctl(PV_IOC_RUN)
pv.ko = kvm-intel.ko (host, VMX root)
  per-CPU VMXON
  pv_vm   (mm ごと、pv_vm.c)        : EPT、guest ページテーブル、スロット、mmu_notifier
  pv_vcpu (スレッドごと、pv_vcpu.c) : VMCS、VPID、レジスタ、FPU 状態
  guest ページテーブル: モジュールが作る静的な表 (1 GiB ページ)。guest からは見えない
  EPT: 空で始め、EPT violation でマップ (VMA の権限どおり)。ページは pin せず mmu_notifier で追従
Linux カーネル (そのまま)
```

### M3 で決めたこと

| 項目 | 決定 | 理由 |
|---|---|---|
| guest ページテーブル | モジュールが静的に作る (VA → GPA を 1 GiB ページで固定)。表は EPT 経由でのみ見え、guest の VA 空間には置かない | ランタイム側でミラーする必要がなく、guest が書き換えられない。保護は EPT だけで行う |
| GPA の割り当て | MAXPHYADDR=46 なので VA(47bit) をそのまま GPA にできない。512 GiB 単位のスロット 127 個を VM 作成時に配置 (低位 4TiB、バイナリ+ヒープ、スタック、mmap 領域を下へ) | Ubuntu は ASLR の幅が広く (PIE が 0x64.. など)、固定の窓では外れた |
| syscall | guest は EFER.SCE=0。SYSCALL は #UD で exit し、RUN が user に戻る。libpv が実行して再入 | sys_call_table に触れない。シグナルや exit も素直に動く |
| arch_prctl(FS/GS) | libpv がエミュレート (guest の FS/GS base だけ変える) | ホスト側スレッドの TLS を壊さない |
| fork/clone | -ENOSYS | M3 ではスレッド/子プロセス非対応 |
| CPU 移動 | VMCS は最後に動いた CPU に残す。別 CPU で動くときは旧 CPU で VMCLEAR (IPI) | KVM と同じ。CPU ごとに active な VMCS の一覧を持ち、offline / VMXOFF 時に VMCLEAR |
| TLB | VMXON 直後に INVEPT/INVVPID (global)。EPT の差し替え時は、その EPTP を使った CPU に次回 entry 前に INVEPT。破棄時は IPI で INVEPT | 解放したページへの古い変換を残さない |
| FPU | `fpu_alloc_guest_fpstate` / `fpu_swap_kvm_fpstate` / `switch_fpu_return` (KVM 用 export) | guest のベクタレジスタ状態をホスト側の C コードから守る |
| VM exit で壊れるホスト状態 | GDT limit、DS/ES、DEBUGCTL、TSS limit、PKRU を RUN の終わりに戻す | |
| guest の特権命令 | ring 3 なので CPU が #GP にする。VMCS の exit 設定 (MSR/IO/HLT など) も残す | 次節を参照 |

### M3 時点の制約

- スレッド、fork 非対応。シグナルハンドラはホスト側 (guest 外) で動く。
- 選ばれたスロットの外の VA は #PF。

### M4 で決めたこと (EPT の同期、KVM と同じ手順)

| 項目 | 決定 | 理由 |
|---|---|---|
| ページの参照 | EPT の leaf は参照を持たない (pin しない) | COW、ページ回収、THP の collapse を妨げない |
| 無効化 | `invalidate_range_start` で範囲の leaf を消し、その EPTP を使った CPU に INVEPT の IPI を送り、`mmu_lock` を持ったまま完了を待つ | カーネルがページを変更・解放する前に、古い変換をなくす。ロックの外で待つと、範囲の重なる別の無効化が「もう消えている」と見て、INVEPT の完了前に戻ってしまう |
| フォールトとの競合 | ページを調べる前に `mmu_seq` を読み、`mmu_lock` の中で再確認する。無効化が進行中か完了済みなら何も入れずに guest を再実行 | 調べた後に解放されたページを入れない |
| entry との競合 | entry 側は `ept_used` を立ててからバリア、無効化側は leaf を消してからバリア | IPI が届くか、新しい EPT を見るかのどちらかになる |
| 書き込み権 | 書き込みとして調べたページ、またはホスト側で既に書き込み可能なページだけ W を付ける | COW とファイルの dirty 管理を壊さない |
| VM_PFNMAP | `follow_pfnmap_start` で PFN を取る。RAM は WB、それ以外は UC | vDSO (vvar) が guest 内で動き、`clock_gettime` に syscall が要らない |
| PV_IOC_FLUSH | デバッグ用に残す。libpv は使わない | |

`tests/m4.sh` の競合テストは、INVEPT を外したモジュールと、再確認を外したモジュールの両方で
失敗することを確認済み (検査として効いている)。

制約: EPT は 4 KiB 単位のみ。ホスト側が THP でも 1 ページずつフォールトする (nested で約 10 µs/ページ)。

### 対象は ring 3、ランタイムは VM の外 (A 案)

Dune は guest ring 0 をアプリ (またはサンドボックスの監視側) に使わせるが、procvisor は ring 0 の機能を
guest に使わせないので、対象アプリを guest ring 3 で動かす。guest ring 0 では何も動かさない。

- 特権命令はネイティブと同じく #GP になり、モジュール側の止め忘れが穴になりにくい。
- SYSCALL (#UD) と VMCALL は ring 3 からも exit するので、出入りの仕組みは変わらない。
- TR limit は 0。ring 3 の I/O 命令は TSS の I/O ビットマップを参照するため、limit を残すと
  プロセス自身のメモリ (アドレス 0 付近) を TSS として読む。
- 同じメモリ空間の host ring 3 に残るコードは ring 3 化だけでは守れない。守り方は「pv-run と syscall の中継」を参照。
- 別案 (B): 監視側を guest ring 0 に置き、ページテーブルの U ビットで守る (Dune の sandbox と同じ)。
  IDT / TSS / syscall 入口が必要になるので、XoM では採らない。対象アプリ側は変えずに後から移れる。

### pv_vm と pv_vcpu の分離

- fd は 2 段: `/dev/procvisor` → VM fd (`CREATE_VM`) → vCPU fd (`CREATE_VCPU`)。vCPU は VM の参照を持つので、
  VM fd を先に閉じてもよい。どちらも作成者と同じ mm のタスクからしか使えない (fork した子では EPERM)。
- EPT テーブルの確保はロックなし。0 埋めしたページを cmpxchg で公開し、負けた側は解放する。
- 権限が増えるだけの差し替えは、フォールトした vCPU が次の entry 前に INVEPT する。他の CPU は最悪でも
  1 回余分にフォールトするだけ。ページが変わる、または権限が減る差し替えは、全 CPU に IPI で INVEPT する。
- guest が作るスレッドも vCPU を 1 つずつ持つ (後述の「スレッド」)。

### pv-run と syscall の中継 (runtime/, kmod/pv_relay.c)

`pv-run` は対象プログラムを読み込むだけのローダー。guest の初期レジスタをモジュールに渡したら、
自分自身を munmap して消える。ホスト側に残るのは 1 ページの中継ループだけ (`runtime/start.S` の `rt_loop`)。

```
ループ: ioctl(PV_IOC_RESUME, 前回の結果)   guest を syscall まで実行。モジュールが番号と引数をレジスタに置いて戻る
        syscall                            guest の syscall をそのまま実行
```

- guest のレジスタと syscall の方針はモジュールが持つ。ループの状態はレジスタだけで、スタックも変数も使わない。
- ループのページは読み取りと実行のみで、`mseal` 済み。カーネル経由でも書き換えられず、
  munmap / mprotect / mremap / 上書き mmap もカーネルが EPERM で拒否する。
- したがって syscall のポインタ引数は検査しない。構造体の中のポインタでも、検査後の書き換えでも結果は同じ。

経緯: 最初はランタイムをホスト側に置き、保護キー (PKU) で守った。PKU に依存したくないので作り直した。
Dune の sandbox は syscall ごとに引数を検査するが、`ioctl` や一覧にない syscall に漏れがあるため採らない。

`pv_relay.c` で拒否、または自前で処理するもの:

| 対象 | 扱い | 理由 |
|---|---|---|
| スレッド (`CLONE_VM | CLONE_THREAD`) | 新しい vCPU で続ける (後の節) | 同上 |
| pthread 以外の共有 (`CLONE_FILES` だけ、スレッドでない `CLONE_VM` など) | ENOSYS | 対象のコードが VM の外で動く |
| シグナル関係 (`sigaction`、`sigprocmask`、`sigreturn`、`sigaltstack`、`ppoll` などのマスク) | モジュールが処理する (後の節) | 同上 |
| fork / exec | 中継し、子も VM に入れる (次の節) | 同上 |
| 他プロセスへの `process_vm_readv/writev` | EPERM | VM に入る前の `pv-run` を書き換えられる |
| `/proc/<pid>/mem` を開く | EACCES (カーネルの `mem_open` を kprobe で止める。リンク、dirfd、bind mount でも同じ) | ページの権限を無視して書ける |
| `ptrace`、`io_uring` | ENOSYS | 同上、または open を検査できない |
| procvisor の ioctl、vCPU fd の操作 | ENOTTY / EBADF | 自前の VM を作られる、vCPU を失う |
| `arch_prctl(FS/GS)` | モジュールが guest の値だけ変える。guest は `WRFSBASE` / `WRGSBASE` で exit なしに変えられるので、使う直前 (取得、fork) に VMCS から読む | ホスト側スレッドに効いてしまう。毎回の exit で読むと、VM の中の VM では読むたびに exit が増える |
| `rseq`、`userfaultfd`、`pkey_*`、`modify_ldt`、shadow stack | ENOSYS | guest では正しく動かない |

制約:
- 少なくとも Linux 6.14 以降が必要 (`exe_file_deny_write_access()` を使う。`mseal` は 6.10 以降)。root 権限が必要 (`/dev/procvisor`、`/proc/self/exe` の設定)。
- スタックは自動で伸びないので、最初から `RLIMIT_STACK` (上限 64 MiB) の大きさで確保する。
- `pv-run` に直接スクリプト (`#!`) は渡せない (VM 内からの exec なら動く)。
- guest が落ちたときは、ネイティブと同じシグナルでプロセスを終え、理由を dmesg に出す。

### fork と exec (kmod/pv_proc.c)

VM 内のプログラムが起動したプロセスも、必ず VM 内で動く。どちらもカーネル側で強制し、プログラムからは迂回できない。

- **fork:** 親が fork を中継する直前に、レジスタ、FPU、XoM の範囲を控える。子は中継ループの中で生まれ、
  最初の `PV_IOC_RESUME` で mm が違うことから子と分かる。そこで自分の mm 用の VM と vCPU を作る。
  どの控えかは中継ループの r12 (ホスト側のレジスタ) で渡すので、guest からは変えられない。
- **exec:** モジュールが binfmt ハンドラを登録し、VM 内のプロセスの exec だけ `pv-run --exec` に差し替える。
  スクリプトのインタプリタと同じ仕組みで、PID は変わらず、`#!` も動く。XoM の設定は引き継ぐ。

制約:
- `vfork` / `posix_spawn` はメモリを共有せず、コピーで代用する (親は待つ)。exec の失敗は、
  `posix_spawn` の戻り値ではなく終了コード 127 で分かる。
- `--shuffle` は exec 先に引き継がない。setuid は効かない。32 ビットのプログラムは EACCES。
- root でなくなったプロセスは exec できない (`/dev/procvisor` を開けない)。

時間 (nested 上の参考値): fork 0.2 ms → 3.4 ms、fork + exec 0.5 ms → 5.7 ms。

### シグナル (kmod/pv_signal.c)

カーネルにハンドラを呼ばせると VM の外で動き、中継ループのレジスタが対象の書けるメモリに保存される。
そこで、ホスト側では**すべてのシグナルを常にブロック**し、カーネルには溜めるだけにさせる
(ハンドラのあるものだけだと、ハンドラを登録したときに他のスレッドのマスクを変えられない)。

1. 到着は signalfd と同じ通知 (`sighand->signalfd_wqh`) で知る。
2. `task_work_add(TWA_SIGNAL)` でホスト側スレッドを syscall や guest から抜けさせる。
   ユーザー空間へ戻る直前に中継ループの位置を見て、まだ発行していない syscall は取り消し、
   中断された syscall の結果はカーネルの再実行処理に渡さず、モジュールが EINTR か再実行かを決める。
3. モジュールがシグナルを取り出し、guest のスタックに guest のレジスタだけを保存してハンドラを始める。
   `rt_sigreturn` も guest のレジスタしか変えないので、フレームを偽造しても脱出には使えない。

- ハンドラのないシグナルは、モジュールがそのシグナルだけブロックを外し、終了や停止をカーネルに任せる。
  `SIGTTIN` / `SIGTTOU` は端末のコードがブロック状態を見るので、ハンドラがなければブロックしない。
- 万一カーネルがハンドラを呼ぼうとしても、中継ループの rsp は 0 なのでプロセスが終了するだけ。
- XoM 違反 (コードの読み取り) は `SIGSEGV` のハンドラがあっても必ず終了させる。生き残れると何度でも試せるため。
- exec 先へのマスクは `pv-run --sigmask` で渡す (ホスト側のマスクにはハンドラの分が混ざっているため)。
- 制約: `io_pgetevents` のマスク指定は ENOSYS。フォールト時の `si_code` は一部簡略。

### スレッド (kmod/pv_proc.c、pv_relay.c)

`clone(CLONE_VM | CLONE_THREAD | ...)` は fork と同じく、guest の状態を取っておいてからホスト側で実行する。
新しいスレッドは中継ループの中から始まり、最初の `PV_IOC_RESUME` で自分用の vCPU を作る。
VM (EPT、XoM の範囲、シグナルハンドラ) と vCPU の fd は共有で、どのスレッドかはモジュールが pid で引く。

同時に動くと成り立たなくなる前提を、それぞれ次のように直した。

| 前提 | 対策 |
|---|---|
| `/proc/<pid>/mem` は開いた後で検査すれば間に合う | 開く前に拒否 (kprobe)。後からの検査だと、別スレッドが先に使える (外すとテストで 14 万回読めた) |
| syscall と XoM の範囲の記録の間に割り込まれない | 対応付けを変える syscall (`mmap` など) と fork は、プロセスごとに 1 つずつ |
| ハンドラ登録時にホスト側のマスクを直せる | 全シグナルを常にブロック (前節) |
| exec の差し替えは VM に 1 つ | スレッドごとに持つ |

- 終了させられている最中のスレッドは、ページの取得も命令の読み取りもできない。それを例外と取り違えず、そのまま終了させる。
- `CLONE_FS` のスレッド作成は、別スレッドの exec 中に EAGAIN になる (ネイティブと同じ)。
  vCPU を作る分だけスレッド作成が遅い (1 本あたり数百 µs) ので、ネイティブより表に出やすい。
- 計測 (nested 上の参考値): `xz -T2` はネイティブ比 +12%。

### XoM (`pv-run --xom=off|log|enforce`、既定は off)

guest で「実行可能かつ書き込み不可」にした領域を、次の 2 つで読めなくする。

| 読む側 | 防ぎ方 |
|---|---|
| guest の命令 | EPT を実行のみにする。読むと EPT violation で VM から出る |
| syscall で代わりに読むカーネル (`write(fd, code, n)` など) | ホスト側のマッピングを `PROT_NONE` にする。普通に EFAULT になる |

モジュールだけが `FOLL_FORCE` でページを取得して EPT に載せる。PKU は使わない。
範囲は、起動時は `pv-run` が `PT_LOAD` から、以後は mmap / mprotect / munmap / mremap の中継時に更新する (`pv_vm.xo`)。

- `enforce`: 読み出しで SIGSEGV。dmesg に `exit 8` と命令、アドレスを出す。
- `log`: その 1 命令だけ読み取りを許可し (Monitor Trap Flag)、`pvctl xomlog` で一覧にする。書き込みは止める。

XoM が有効なとき、実行のみとして管理していないページ (RWX を除く) は実行できない。vDSO と中継ループは読めるが動かせない。
vDSO は auxv から外すので、時刻取得は syscall になる。

計測 (Ubuntu 24.04、2026-12-14、約 50 種類のプログラム):

- 自分のコードを読むのは `libcrypto.so.3` だけだった。手書きアセンブリが定数表を `.text` に置くため。
  影響: sha1 / sha2 / sha3 / aes / chacha20 / camellia / rsa / ec / ed25519、Python の hashlib と ssl、ssh-keygen。
- 観測した読み出し先は、`libcrypto` の実行可能 820 ページ中 47 ページ。使った機能の分だけなので下限。
- 時間は `--xom=off` と比べて最大 3% ほどの増加 (nested 上の参考値)。

守れないもの:
- コードの中身は、同じファイルを open して読む、または読み取り専用で別に mmap すれば分かる。
  XoM が意味を持つのは、メモリ上のコードがファイルと異なる (ロード時に並べ替える) 場合。
- 書き込みと実行を両方許したマッピング (RWX) は対象外で、読める。
- `libcrypto` を使うプログラムは `enforce` では未対応 (落ちる)。当面このまま。

### コードの並べ替えと実演 (runtime/shuffle.c, demo/)

XoM の効果を示すには、メモリ上のコードがファイルと違う必要がある。`pv-run --shuffle` が起動のたびに関数の順序を変える。

並べ替え:
- 対象は `demo/Makefile` のオプション (`-ffunction-sections -static-pie -Wl,--emit-relocs` など) で作った、libc を使わない自作プログラム。
  必要な情報 (`.symtab`、コードの再配置情報) がなければ起動を拒否する。glibc や既存バイナリは対象外。
- ローダーがコードを匿名メモリに新しい順序で写し、関数をまたぐ参照とデータ内の関数ポインタを直してから XoM にする。
- 乱数は `getrandom`。並び順は pv-run のメモリにしかなく、pv-run は guest の開始前に消える。
- 当て推量を防ぐため、対象にはダミーの関数を 1024 個入れる。

攻撃の想定: 攻撃者は実行ファイルを持ち、任意アドレスの読み取り、書き込み、関数ポインタ 1 個の上書きができる。
目標は、データからは参照されない関数 `secret_action` を呼ぶこと。攻撃側は VM の外の Python で、対象とはパイプで話す。

結果 (`tests/demo.sh`、各 100 回起動した成功回数、2026-12-14):

| 攻撃 | 対策なし | 並べ替えのみ | XoM のみ | 両方 |
|---|---|---|---|---|
| 1. ファイルの配置から位置を計算 | 100 | 0 | 100 | 0 |
| 2a. メモリ上のコードを読んで探す (JIT-ROP)、対象自身の読み取り | 100 | 100 | 0 | 0 |
| 2b. 同、`write(2)` でカーネルに読ませる | 100 | 100 | 0 | 0 |
| 3. データ内の関数ポインタを使う | 100 | 100 | 100 | 100 |

読み方と限界:
- 3 だけは、ポインタがデータ内にある関数を目標にしている。止めるには Readactor のコードポインタ隠蔽が必要。
- 1 の失敗のうち約半分はプログラムが落ちない (別の関数が普通に戻る)。落ちない外れは繰り返せるので、
  同じプロセスで何度も試す攻撃はこの数字より強い。この実演では 1 回しか試していない。
- 攻撃者が 1 つの関数を丸ごと呼ぶだけの想定。ROP チェーンやデータのみの攻撃は試していない。

## マイルストーン

| # | 内容 | 完了条件 |
|---|---|---|
| M0 | 機能確認 (`pv_probe`) | EC2 で `execute_only=yes` |
| M1 | per-CPU の VMXON/VMXOFF | 全 CPU で ON/OFF を繰り返しても落ちない |
| M2 | 自プロセスを VM に入れて戻る | ioctl で VM entry し、VMCALL で戻る |
| M3 | syscall 中継 | guest から `write(1, ...)` が出力される (済) |
| M4 | EPT の遅延作成と mmu_notifier | malloc / mmap / munmap を繰り返すテストが通る (済) |
| M4.1 | 対象を guest ring 3 へ、execve / execveat の拒否 | 特権命令が #GP で止まる (済) |
| M4.2 | `pv_vm` (mm ごと) と `pv_vcpu` (スレッドごと) の分離 | M3 / M4 のテストと、複数 vCPU のテスト (`tests/smp.sh`) が通る (済) |
| M4.3 | `pv-run`: 対象プログラムを最初の命令から guest で動かし、ホスト側に書き換え可能なものを残さない | 既存プログラムがネイティブと同じ結果、攻撃テストが通る (済、`tests/run.sh`) |
| M5 | XoM。guest の読み出しは EPT、syscall 経由はホスト側の `PROT_NONE` で防ぐ | コード読み出しで違反を検出、通常実行は継続 (済、`tests/xom.sh`。`libcrypto` の扱いは未決) |
| M5.1 | vDSO と中継ループのページを guest で実行できなくする | 両方を実行するテストが `enforce` で止まる (済、`tests/xom.sh`) |
| M5.2 | 関数単位の並べ替え (`--shuffle`) と攻撃の実演 | 片方だけでは破られ、両方で止まる (済、`tests/demo.sh`) |
| M6.1 | fork / exec の継承 | シェル、gcc、make などがネイティブと同じ結果で、子も VM 内で動く (済、`tests/proc.sh`) |
| M6.2 | シグナルハンドラ | ハンドラが VM 内で動き、`dash` の `wait` と `xargs` がネイティブと同じになる (済、`tests/sig.sh`) |
| M6.3 | スレッド | open の検査の競合をなくし、pthread を使うプログラムが動く (済、`tests/thr.sh`) |
| M7 | 評価 | nested 上なので性能は参考値 |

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

- `libcrypto` のようにコード内のデータを読むライブラリの扱い (ページ単位の除外、ファイル単位の除外、再ビルド)。
