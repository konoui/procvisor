#!/usr/bin/env python3
"""Draw the figures of docs/figures as SVG: python3 docs/figures/make.py"""
import os
from xml.sax.saxutils import escape

OUT = os.path.dirname(os.path.abspath(__file__))
W = 800
FONT = "'Hiragino Sans','Hiragino Kaku Gothic ProN','Noto Sans JP','Noto Sans CJK JP',sans-serif"
MONO = "'SFMono-Regular',Menlo,Consolas,'Noto Sans Mono CJK JP',monospace"

INK, MUTED, LINE = "#1f2937", "#6b7280", "#d1d5db"
KIND = {  # fill, stroke, title color
    "guest": ("#e8f1fd", "#2f6fd1", "#1d4f9e"),     # VMX non-root
    "host": ("#e7f6ec", "#2e8b57", "#1e6b41"),      # host user space
    "module": ("#fdf0e4", "#d9822b", "#9a5212"),    # pv.ko
    "kernel": ("#f1f2f5", "#6b7280", "#374151"),    # Linux itself
    "bad": ("#fdecec", "#d64545", "#a12828"),
    "good": ("#e7f6ec", "#2e8b57", "#1e6b41"),
    "plain": ("#ffffff", "#9ca3af", "#1f2937"),
    "note": ("#fafafa", "#d1d5db", "#1f2937"),
}


class Svg:
    def __init__(self, h, title):
        self.h, self.parts = h, []
        self.parts.append('<rect x="1" y="1" width="%d" height="%d" rx="14" fill="#ffffff" '
                          'stroke="#e5e7eb" stroke-width="2"/>' % (W - 2, h - 2))
        self.text(24, 40, title, 21, weight=700)

    def text(self, x, y, s, size=15, color=INK, weight=400, anchor="start", mono=False):
        self.parts.append('<text x="%g" y="%g" font-size="%g" fill="%s" font-weight="%d" '
                          'text-anchor="%s" font-family="%s" xml:space="preserve">%s</text>'
                          % (x, y, size, color, weight, anchor, MONO if mono else FONT, escape(s)))

    def lines(self, x, y, items, size=15, color=INK, gap=None, anchor="start", mono=False,
              weight=400):
        gap = gap or size * 1.5
        for i, s in enumerate(items):
            self.text(x, y + i * gap, s, size, color, weight, anchor, mono)

    def box(self, x, y, w, h, kind="plain", title=None, body=(), dashed=False, center=True,
            size=15, tsize=16, rx=10):
        fill, stroke, tcolor = KIND[kind]
        self.parts.append('<rect x="%g" y="%g" width="%g" height="%g" rx="%g" fill="%s" '
                          'stroke="%s" stroke-width="1.6"%s/>'
                          % (x, y, w, h, rx, fill, stroke,
                             ' stroke-dasharray="6 4"' if dashed else ""))
        n = (1 if title else 0) + len(body)
        gap = size * 1.45
        y0 = y + h / 2 - (n - 1) * gap / 2 + size * 0.36
        tx, anchor = (x + w / 2, "middle") if center else (x + 14, "start")
        if title:
            self.text(tx, y0, title, tsize, tcolor, 700, anchor)
            y0 += gap
        self.lines(tx, y0, body, size, INK, gap, anchor)

    def region(self, x, y, w, h, kind, label):
        fill, stroke, tcolor = KIND[kind]
        self.parts.append('<rect x="%g" y="%g" width="%g" height="%g" rx="12" fill="%s" '
                          'fill-opacity="0.55" stroke="%s" stroke-width="1.4" '
                          'stroke-dasharray="2 3"/>' % (x, y, w, h, fill, stroke))
        self.text(x + 12, y + 20, label, 13, tcolor, 700)

    def arrow(self, pts, color=INK, label=None, at=None, dashed=False, lsize=14,
              anchor="middle", lcolor=None):
        d = "M" + " L".join("%g %g" % p for p in pts)
        mid = "a" + color.strip("#")
        if mid not in "".join(self.parts[:1]):
            pass
        self.parts.append('<path d="%s" fill="none" stroke="%s" stroke-width="1.8"%s '
                          'marker-end="url(#%s)"/>'
                          % (d, color, ' stroke-dasharray="5 4"' if dashed else "", mid))
        self._markers = getattr(self, "_markers", set()) | {color}
        if label:
            lx, ly = at
            self.text(lx, ly, label, lsize, lcolor or color, 400, anchor)

    def num(self, x, y, n, color="#374151"):
        self.parts.append('<circle cx="%g" cy="%g" r="11" fill="%s"/>' % (x, y, color))
        self.text(x, y + 5, str(n), 13, "#ffffff", 700, "middle")

    def raw(self, s):
        self.parts.append(s)

    def save(self, name):
        markers = "".join(
            '<marker id="a%s" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" '
            'markerHeight="7" orient="auto-start-reverse"><path d="M0 0 L10 5 L0 10 z" '
            'fill="%s"/></marker>' % (c.strip("#"), c) for c in sorted(getattr(self, "_markers", ())))
        svg = ('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d" width="%d" '
               'height="%d" role="img">\n<defs>%s</defs>\n%s\n</svg>\n'
               % (W, self.h, W, self.h, markers, "\n".join(self.parts)))
        with open(os.path.join(OUT, name), "w") as f:
            f.write(svg)


def overview():
    s = Svg(660, "Dune と procvisor: どこで何が動くか")
    for cx, name, sub in ((205, "Dune", "Belay et al., OSDI 2012"),
                          (595, "procvisor", "このリポジトリ")):
        s.text(cx, 78, name, 20, weight=700, anchor="middle")
        s.text(cx, 98, sub, 13, MUTED, anchor="middle")
    s.raw('<line x1="400" y1="62" x2="400" y2="500" stroke="%s" stroke-dasharray="4 4"/>' % LINE)

    # Dune
    s.region(36, 112, 338, 170, "guest", "VMX non-root")
    s.box(52, 140, 306, 50, "plain", "ring 3 (任意)", ["閉じ込めたいコード"], dashed=True, size=14)
    s.box(52, 200, 306, 68, "guest", "ring 0: アプリ + libdune", ["ページテーブル・例外を直接使う"],
          size=14)
    s.arrow([(205, 268), (205, 328)], INK, "syscall → VMCALL", (215, 304), anchor="start")
    s.box(36, 330, 338, 62, "module", "dune.ko (VMX root)", ["カーネルの syscall 処理を直接呼ぶ"],
          size=14)
    s.box(36, 404, 338, 40, "kernel", "Linux カーネル")

    # procvisor
    s.region(426, 112, 222, 170, "guest", "VMX non-root")
    s.box(440, 140, 194, 64, "guest", "ring 3: アプリ + libc", ["再コンパイル不要"], size=14)
    s.box(440, 214, 194, 54, "plain", "ring 0: 空", ["表はモジュールが用意"], dashed=True, size=14)
    s.box(660, 112, 106, 170, "host", "host ring 3", ["中継ループ", "r-x 1 ページ", "mseal 済み", "rsp = 0"],
          size=13, tsize=14)
    s.box(426, 330, 222, 62, "module", "pv.ko (VMX root)", ["syscall ごとに判断"], size=14)
    s.box(426, 404, 340, 40, "kernel", "Linux カーネル")
    s.arrow([(500, 268), (500, 328)], INK)
    s.num(482, 300, 1)
    s.arrow([(648, 361), (700, 361), (700, 284)], INK)
    s.num(718, 340, 2)
    s.arrow([(744, 282), (744, 402)], INK)
    s.num(762, 368, 3)
    s.lines(426, 466, ["① SYSCALL は #UD で VM exit", "② 中継する syscall を返す",
                       "③ ホストの普通の syscall として実行"], 13, MUTED, 17)

    # the differences, side by side
    rows = [("アプリの特権", "guest の ring 0", "guest の ring 3 のまま"),
            ("syscall", "VMCALL → dune.ko が実行", "pv.ko が判断 → ホストで実行"),
            ("ページテーブル", "アプリが管理", "モジュールが固定で用意"),
            ("ねらい", "特権機能をアプリに渡す", "コードを読めなくする (XoM)")]
    for i, (what, dune, pv) in enumerate(rows):
        y = 522 + i * 32
        if i % 2 == 0:
            s.raw('<rect x="24" y="%d" width="752" height="32" rx="6" fill="#f3f4f6"/>' % y)
        s.text(205, y + 22, dune, 15, anchor="middle")
        s.text(400, y + 22, what, 13, MUTED, 700, "middle")
        s.text(595, y + 22, pv, 15, KIND["guest"][2], 700, "middle")
    s.save("01-overview.svg")


def relay():
    s = Svg(720, "syscall の中継: 判断はカーネル、実行はホストのユーザー空間")
    lanes = [(110, "guest", "アプリ", "VMX non-root, ring 3"),
             (305, "module", "pv.ko", "VMX root"),
             (500, "host", "中継ループ", "host ring 3"),
             (690, "kernel", "Linux", "カーネル")]
    for x, kind, name, sub in lanes:
        s.box(x - 82, 62, 164, 54, kind, name, [sub], size=13, tsize=16)
        s.raw('<line x1="%d" y1="116" x2="%d" y2="488" stroke="%s" stroke-width="1.5" '
              'stroke-dasharray="4 4"/>' % (x, x, LINE))
    s.arrow([(110, 152), (303, 152)], INK, "① SYSCALL → #UD → VM exit", (206, 143))
    s.box(214, 168, 182, 90, "module", None, ["② 判断", "拒否 / エミュレート", "/ 中継"], size=14)
    s.arrow([(305, 286), (498, 286)], INK, "③ ioctl が戻る (rax = 番号)", (402, 277))
    s.arrow([(500, 330), (688, 330)], INK, "④ syscall", (594, 321))
    s.arrow([(690, 368), (502, 368)], MUTED, "結果", (594, 359), dashed=True)
    s.arrow([(500, 414), (307, 414)], INK, "⑤ ioctl(RESUME, 結果)", (402, 405))
    s.arrow([(305, 462), (112, 462)], INK, "⑥ rax = 結果 で VM entry", (208, 453))

    s.text(24, 530, "中継ループ (runtime/start.S)", 15, weight=700)
    code = ["1: mov  $__NR_ioctl, %eax", "   mov  %ebx, %edi       # vCPU の fd",
            "   mov  $RESUME, %esi", "   syscall              # guest を実行",
            "   test %rax, %rax", "   js   9f", "   syscall              # guest の syscall",
            "   mov  %rax, %rdx", "   jmp  1b"]
    s.box(24, 542, 392, 162, "note", rx=8)
    s.lines(38, 564, code, 13, INK, 17, mono=True)
    s.text(440, 530, "このループが守られる理由", 15, weight=700)
    s.lines(440, 566, ["・r-x + mseal: 書き換えも移動もできない", "・スタックなし (rsp = 0)",
                       "・状態はレジスタだけ", "・pv-run 本体は起動後に unmap",
                       "・ポインタ引数は検査不要", "  (カーネルはプロセスの権限で書く)"], 15, gap=24)
    s.save("02-syscall-relay.svg")


def xom():
    s = Svg(610, "execute-only memory: 同じページの 3 つの見え方 (--xom=enforce)")
    cols = [(180, "guest から (EPT)", "guest"), (385, "ホストのページテーブル", "kernel"),
            (590, "pv.ko", "module")]
    for x, name, kind in cols:
        s.box(x, 66, 190, 40, kind, name, tsize=15)
    rows = [(118, "コード (.text)", [("実行のみ (X)", "good"), ("PROT_NONE", "kernel"),
                                    ("FOLL_FORCE で取得", "module")]),
            (178, "データ・スタック", [("VMA の権限どおり", "plain"), ("VMA の権限どおり", "plain"),
                                    ("いつもどおり", "plain")])]
    for y, name, cells in rows:
        s.text(24, y + 31, name, 15, weight=700)
        for (x, _, _), (txt, kind) in zip(cols, cells):
            s.box(x, y, 190, 48, kind, None, [txt], tsize=15)

    s.text(24, 280, "コードを読もうとすると", 17, weight=700)
    tries = [("guest で mov などを使って読む", "EPT violation で必ず終了", "ハンドラでも捕まえさせない"),
             ("write(2) でカーネルに読ませる", "EFAULT", "ホストでは PROT_NONE"),
             ("/proc/self/mem を開く", "open を拒否", "kprobe で mem_open を止める"),
             ("mprotect(PROT_READ | PROT_EXEC)", "execute-only のまま", "PROT_READ は効かない")]
    for i, (what, res, why) in enumerate(tries):
        y = 298 + i * 66
        s.box(24, y, 330, 54, "plain", None, [what], size=15)
        s.arrow([(358, y + 27), (398, y + 27)], MUTED)
        s.box(402, y, 374, 54, "bad" if i == 0 else "good", res, [why], size=13, tsize=15)
    s.text(24, 588, "例外は RWX (JIT 用) だけ: 読めて実行もできる。vDSO など読めるコードは実行させない", 14, MUTED)
    s.save("03-execute-only.svg")


def address():
    s = Svg(600, "アドレス変換: guest の表は固定、EPT は必要な分だけ")
    chain = [("guest VA", "47 bit", "guest"), ("guest の表", "固定", "module"),
             ("GPA", "46 bit", "guest"), ("EPT", "あとから張る", "module"),
             ("物理アドレス", "ホスト", "kernel")]
    for i, (name, sub, kind) in enumerate(chain):
        x = 24 + i * 152
        s.box(x, 70, 120, 56, kind, name, [sub], size=13, tsize=15)
        if i:
            s.arrow([(x - 30, 98), (x - 2, 98)], INK)
    s.lines(176, 152, ["モジュールが作る", "1 GiB ページ", "guest からは見えない"], 13, MUTED, 18,
            anchor="middle")
    s.lines(480, 152, ["最初は空", "フォールトで", "VMA どおりの権限"], 13, MUTED, 18, anchor="middle")

    s.text(24, 224, "VA を 512 GiB のスロット単位で GPA に詰める (MAXPHYADDR = 46 bit のため)", 15,
           weight=700)
    s.text(24, 272, "VA", 14, MUTED, 700)
    s.raw('<rect x="60" y="256" width="716" height="24" rx="4" fill="#f9fafb" stroke="%s"/>' % LINE)
    # 128 TiB wide: low 4 TiB, PIE at 0x55.. (about 2/3), mmap area below the stack at the top
    segs = [(60, 24, "#e9d5ff"), (530, 30, "#bfdbfe"), (618, 142, "#bbf7d0"), (760, 16, "#fde68a")]
    for x, w, c in segs:
        s.raw('<rect x="%d" y="256" width="%d" height="24" rx="4" fill="%s" stroke="#6b7280"/>' % (x, w, c))
    s.text(60, 250, "低位 4 TiB", 13, MUTED)
    s.text(545, 250, "バイナリ・ヒープ", 13, MUTED, anchor="middle")
    s.text(689, 250, "mmap 領域 (下へ伸びる)", 13, MUTED, anchor="middle")
    s.text(776, 300, "スタック", 13, MUTED, anchor="end")
    s.text(24, 368, "GPA", 14, MUTED, 700)
    s.raw('<rect x="60" y="352" width="358" height="24" rx="4" fill="#f9fafb" stroke="%s"/>' % LINE)
    gsegs = [(60, 22, "#e9d5ff"), (82, 25, "#bfdbfe"), (107, 6, "#fde68a"), (113, 302, "#bbf7d0"),
             (415, 3, "#e5e7eb")]
    for x, w, c in gsegs:
        s.raw('<rect x="%d" y="352" width="%d" height="24" rx="3" fill="%s" stroke="#6b7280"/>' % (x, w, c))
    for (vx, vw, _), (gx, gw, _) in zip([segs[0], segs[1], segs[3], segs[2]], gsegs[:4]):
        s.raw('<path d="M%d 282 L%d 350 L%d 350 L%d 282 z" fill="#9ca3af" fill-opacity="0.15" '
              'stroke="#9ca3af" stroke-dasharray="3 3"/>' % (vx, gx, gx + gw, vx + vw))
    s.text(60, 398, "割り当て順: 低位 → バイナリ・ヒープ → スタック → 残りはすべて mmap 領域", 13, MUTED)
    s.lines(440, 362, ["右端の 1 スロットは内部用", "(guest の表を置く)"], 13, MUTED, 18)

    s.box(24, 430, 366, 146, "note", rx=10)
    s.text(40, 458, "EPT violation のとき", 16, weight=700)
    s.lines(40, 488, ["1. find_vma で権限を確かめる", "2. get_user_pages でページを得る",
                      "3. 途中で変化がなければ EPT に張る"], 14, gap=26)
    s.box(410, 430, 366, 146, "note", rx=10)
    s.text(426, 458, "ホストがページを動かす・捨てるとき", 16, weight=700)
    s.lines(426, 488, ["1. mmu_notifier で知る", "2. EPT のエントリを消す",
                       "3. 使った全 CPU で INVEPT (ページは pin しない)"], 14, gap=26)
    s.save("05-address-translation.svg")


def signals():
    s = Svg(650, "シグナル: カーネルには配らせず、モジュールが guest に配る")
    steps = [("kill(pid, SIGUSR1)", "ホストでは常にブロック (SIGKILL などを除く)、溜まるだけ", "kernel"),
             ("到着を知る", "signalfd と同じ待ち行列 (signalfd_wqh)", "module"),
             ("スレッドを起こす", "task_work (TWA_SIGNAL) で syscall や guest から抜けさせる", "module"),
             ("どこで止まったか見る", "中継ループの位置で、取り消すか結果を残すか決める", "module"),
             ("guest に配る", "guest のスタックに rt_sigframe (guest のレジスタだけ)", "module"),
             ("guest でハンドラを実行", "rt_sigreturn もモジュールがエミュレート", "guest")]
    for i, (title, body, kind) in enumerate(steps):
        y = 64 + i * 86
        s.box(48, y, 420, 64, kind, title, [body], center=False, size=13, tsize=15)
        s.num(28, y + 32, i + 1)
        if i:
            s.arrow([(258, y - 22), (258, y - 2)], MUTED)

    s.text(492, 82, "④ 中継ループのどこにいたか", 15, weight=700)
    s.box(492, 96, 286, 196, "note", rx=8)
    code = ["mov  $__NR_ioctl, %eax", "mov  %ebx, %edi", "mov  $RESUME, %esi",
            "syscall           # RESUME", "test %rax, %rax", "js   9f", "syscall           # guest の分",
            "mov  %rax, %rdx"]
    s.raw('<rect x="498" y="191" width="274" height="66" rx="5" fill="#fde68a" fill-opacity="0.55"/>')
    s.raw('<rect x="498" y="259" width="274" height="22" rx="5" fill="#fecaca" fill-opacity="0.7"/>')
    s.lines(506, 118, code, 13, INK, 22, mono=True)
    s.raw('<rect x="492" y="304" width="16" height="16" rx="3" fill="#fde68a"/>')
    s.raw('<rect x="492" y="360" width="16" height="16" rx="3" fill="#fecaca"/>')
    s.lines(516, 317, ["まだ発行していない", "→ 取り消して RESUME へ"], 14, gap=22)
    s.lines(516, 373, ["syscall の途中で止まった", "→ -ERESTART* はモジュールへ。",
                       "   EINTR か再実行かを決める"], 14, gap=22)
    s.box(492, 448, 286, 168, "note", rx=10)
    s.lines(506, 474, ["ハンドラのないシグナル", "  → そのシグナルだけ外して", "     カーネルに任せる",
                       "XoM 違反は捕まえさせない", "万一カーネルが配っても", "  rsp = 0 で終了するだけ"],
            14, gap=24)
    s.save("06-signals.svg")


def processes():
    s = Svg(640, "fork・exec・スレッド: 子もスレッドも VM の中で続ける")
    cols = [(18, "fork", [
        ("guest: fork()", [], "guest"),
        ("状態を取っておく", ["レジスタ・FPU・XoM の範囲・", "ハンドラを id 付きで保存"], "module"),
        ("ホストで clone", ["子は中継ループから始まる"], "host"),
        ("子の最初の RESUME", ["mm が違う → 新しい VM と", "vCPU を id から作る"], "module"),
        ("guest は 0 を受け取る", [], "guest")]),
        (278, "exec", [
        ("guest: execve(prog)", [], "guest"),
        ("カーネルの binfmt", ["pv.ko の handler が最初に", "呼ばれる"], "module"),
        ("代わりに pv-run を起動", ["--xom=… --sigmask=…", "--exec prog 引数…"], "host"),
        ("prog は新しい VM で動く", [], "guest")]),
        (538, "スレッド", [
        ("guest: pthread_create", ["clone(CLONE_THREAD …)"], "guest"),
        ("ホストで clone", ["中継ループから始まる"], "host"),
        ("自分の vCPU を作る", ["VM・XoM・ハンドラは共有"], "module")])]
    for x, name, steps in cols:
        s.text(x + 122, 76, name, 18, weight=700, anchor="middle")
        y = 92
        for i, (title, body, kind) in enumerate(steps):
            h = 44 + 21 * len(body)
            if i:
                s.arrow([(x + 122, y - 16), (x + 122, y - 2)], MUTED)
            s.box(x, y, 244, h, kind, title, body, size=13, tsize=15)
            y += h + 18
    s.box(278, 470, 244, 72, "note", None, ["置き換えはカーネルの中:", "guest は口出しできない"], size=14)
    s.box(538, 340, 244, 160, "note", rx=10)
    s.text(552, 366, "同時に動くための対策", 15, weight=700)
    s.lines(552, 394, ["・/proc/self/mem は", "  open の時点で拒否", "・mmap などは 1 つずつ",
                       "・全シグナルを常にブロック"], 14, gap=24)
    s.text(24, 606, "fork 0.2 → 3.4 ms、fork + exec 0.5 → 6 ms、xz -T2 は +12% (nested 上の参考値)", 14, MUTED)
    s.save("07-processes.svg")


def demo():
    s = Svg(470, "攻撃が成功した回数 (各 100 回)")
    attacks = [["ファイルから", "位置を推測"], ["メモリ上の", "コードを読む"], ["write(2) で", "コードを出させる"],
               ["データの", "ポインタを書換"]]
    configs = [("対策なし", [100, 100, 100, 100]), ("並べ替え", [0, 100, 100, 100]),
               ("XoM", [100, 0, 0, 100]), ("両方", [0, 0, 0, 100])]
    x0, cw, y0, ch = 170, 150, 62, 58
    for j, a in enumerate(attacks):
        s.lines(x0 + j * cw + cw / 2, y0 + 20, a, 14, INK, 20, anchor="middle", weight=700)
    for i, (name, vals) in enumerate(configs):
        y = y0 + 56 + i * ch
        s.text(24, y + 34, name, 16, weight=700)
        for j, v in enumerate(vals):
            kind = "bad" if v else "good"
            s.box(x0 + j * cw + 6, y + 4, cw - 12, ch - 8, kind, None, [], rx=8)
            s.text(x0 + j * cw + cw / 2, y + 36, "%d" % v, 20, KIND[kind][2], 700, "middle")
    s.lines(24, 380, ["並べ替え (--shuffle) は位置の推測を、XoM はコードを読む手段を奪う。",
                      "両方そろうと、コードを使う 3 つの攻撃はすべて 0 回。",
                      "データだけを書き換える攻撃は対象外 (防がない)。"], 14, MUTED, 24)
    s.save("08-demo-results.svg")


def protect():
    s = Svg(720, "中継ループを書き換えさせない: mseal とページの権限")
    steps = [("mmap (RW)", "ループをコピー", "host"), ("mprotect (R+X)", "書き込み不可に", "host"),
             ("mseal", "権限・配置を封印", "host"), ("pv-run を munmap", "残るのはループだけ", "host")]
    for i, (name, sub, kind) in enumerate(steps):
        x = 24 + i * 190
        s.box(x, 62, 172, 56, kind, name, [sub], size=13, tsize=15)
        if i:
            s.arrow([(x - 30, 90), (x - 2, 90)], INK)

    s.text(24, 156, "書き換えの経路", 14, MUTED, 700)
    s.text(352, 156, "止めるもの", 14, MUTED, 700)
    s.text(574, 156, "結果", 14, MUTED, 700)
    rows = [("guest から直接書く", "EPT (ホストの権限を写す)", "guest", "EPT violation で終了"),
            ("read(2)・process_vm_writev で書かせる", "ページが書き込み不可", "kernel", "EFAULT"),
            ("mprotect・munmap・mremap", "mseal", "host", "EPERM"),
            ("mmap で上書き・madvise で捨てる", "mseal", "host", "EPERM"),
            ("/proc/self/mem に書く", "pv.ko (open を拒否)", "module", "EACCES"),
            ("ptrace・io_uring", "pv.ko", "module", "ENOSYS"),
            ("prctl(PR_SET_MM)・pkey_mprotect", "pv.ko", "module", "EINVAL / ENOSYS"),
            ("vCPU の fd を閉じる・上書きする", "pv.ko", "module", "EBADF")]
    for i, (what, by, kind, res) in enumerate(rows):
        y = 168 + i * 50
        s.box(24, y, 316, 42, "plain", None, [what], size=14, center=False)
        s.box(352, y, 210, 42, kind, None, [by], size=13)
        s.box(574, y, 202, 42, "bad" if i == 0 else "good", None, [res], size=14)

    s.box(24, 584, 752, 112, "note", rx=10)
    s.text(40, 612, "書き換える相手がそもそも少ない", 16, weight=700)
    s.lines(40, 640, ["・ループはスタックも変数も使わない (rsp = 0、状態は rbx = fd と rdx = 結果だけ)",
                      "・guest が書けるメモリに、ホスト側の状態は何も置かない",
                      "→ syscall のポインタ引数は検査しなくてよい (最初は PKU で守っていたが、使わない形にした)"],
            14, gap=24)
    s.save("09-relay-protection.svg")


def xom_flow():
    s = Svg(720, "execute-only の作り方: mmap / mprotect を途中で書き換える")
    s.text(24, 66, "--xom=enforce のとき。起動時は pv-run が ELF の PT_LOAD から範囲を作り、以後は次の流れで更新する", 13, MUTED)
    steps = [("guest: mmap / mprotect (R + X)", "PROT_READ | PROT_EXEC。ld.so の読み込みなど", "guest"),
             ("pv.ko: 実行可で書き込み不可 → XoM にする", "範囲の更新は 1 つずつ (スレッドと競合しない)", "module"),
             ("ホストには PROT_NONE で発行する", "カーネル経由 (write(2) など) では読めなくなる", "host"),
             ("成功したら範囲を記録する", "pv_vm.xo (maple tree) に保存し、古い EPT を消す", "module"),
             ("guest が実行 → EPT violation", "FOLL_FORCE でページを取り、EPT に X だけで張る", "guest"),
             ("guest が読む → 範囲内なので終了", "log モードは記録して 1 命令だけ読ませる (MTF)", "bad")]
    for i, (title, body, kind) in enumerate(steps):
        y = 86 + i * 84
        s.box(48, y, 396, 62, kind, title, [body], center=False, size=13, tsize=15)
        s.num(28, y + 31, i + 1)
        if i:
            s.arrow([(246, y - 20), (246, y - 2)], MUTED)

    s.text(470, 104, "ほかの syscall", 16, weight=700)
    rows = [("munmap", ["範囲から外す"], "plain"),
            ("mremap", ["範囲ごと移す", "コードとデータをまたぐと EFAULT"], "plain"),
            ("shmat(SHM_EXEC)", ["拒否 (範囲を記録できない)"], "good"),
            ("PROT_READ に戻す", ["読めるが、実行できない"], "good"),
            ("RWX (JIT など)", ["対象外: 読めて実行もできる"], "plain"),
            ("vDSO・中継ループ", ["読めるので実行させない", "vDSO は auxv から外す"], "good")]
    y = 118
    for title, body, kind in rows:
        h = 34 + 19 * len(body)
        s.box(470, y, 306, h, kind, title, body, center=False, size=13, tsize=14)
        y += h + 10
    s.box(24, 602, 752, 96, "note", rx=10)
    s.text(40, 630, "使うのは 2 つだけ (PKU は使わない)", 16, weight=700)
    s.lines(40, 658, ["・guest の命令から: EPT を実行のみにする", "・カーネル経由から: ホストのマッピングを PROT_NONE にする"],
            14, gap=24)
    s.save("04-execute-only-mapping.svg")


if __name__ == "__main__":
    for f in (overview, relay, xom, xom_flow, address, signals, processes, demo, protect):
        f()
