# 図

`python3 docs/figures/make.py` で生成する (SVG を直接編集しない)。幅 800、日本語、白い背景板つき。

| ファイル | 内容 |
|---|---|
| `01-overview.svg` | Dune との比較。アプリが guest の ring 3 にいて、syscall の判断がカーネル側にあること |
| `02-syscall-relay.svg` | syscall の中継の流れと、中継ループ (runtime/start.S) |
| `03-execute-only.svg` | EPT・ホストのページテーブル・pv.ko から見たコードページと、コードを読む手段への対策 |
| `04-execute-only-mapping.svg` | execute-only を作る流れ (mmap / mprotect を PROT_NONE に書き換えて範囲を記録) と、ほかの syscall の扱い |
| `05-address-translation.svg` | VA → GPA のスロット配置、EPT を張る・消すタイミング |
| `06-signals.svg` | シグナルをカーネルに配らせず、モジュールが guest に配る流れ |
| `07-processes.svg` | fork・exec・スレッドを VM の中で続ける仕組み |
| `08-demo-results.svg` | demo/ の攻撃の成功回数 (並べ替えと XoM の組み合わせ) |
| `09-relay-protection.svg` | 中継ループを書き換えさせない仕組み (mseal、ページの権限、EPT、pv.ko の方針) |
