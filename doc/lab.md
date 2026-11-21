# lab：一条命令跑我们自己的演示

`tools/lab.py` 只做编排（内核 build-inputs → ones ABI → bundle → guest），
判定仍然来自 `production_runner` 的 `exit_reason` 与解码后的 `main_status`。
它不复制任何 runner 逻辑，也不改 `smoke.py`。

## 用法

```bash
cd ~/Code/ones
python3 tools/lab.py                 # 列出实验
python3 tools/lab.py fb              # 显存面板（默认注入鼠标 + 截图）
python3 tools/lab.py ps2             # PS/2 全链路（键盘 press+release 与鼠标移动都要到）
python3 tools/lab.py keys            # 只打键：红证人，指针侧应报"无位移"
python3 tools/lab.py mouse           # 只鼠标：红证人，键盘侧应报"零投递"
python3 tools/lab.py com2            # COM2 grant：真实中断 + 撤根唤醒等待者
```

可调项：`--mouse dx,dy`、`--keys a`、`--interval`、`--limit`、`--shot/--no-shot`、
`--kernel-rebuild`（内核或 ABI 变了才需要，一次约 3~5 分钟）、`--firmware`。

关掉注入：`--mouse none` / `--keys none`。

## 输出

```
证据目录: out/lab/runs/fb-20261121T145133
exit_reason=root-main-thread-exit
guest: main_state=exited main_source=thread-exit ...
截图: out/lab/runs/fb-20261121T145133/frame-view.png
```

`frame-view.png` 是转换后的真 PNG：runner 的 screendump 写的是 PPM
（即使文件名是 .png），`lab.py` 用 PIL 转一份方便直接打开。

## 判读

| exit_reason | 含义 |
|---|---|
| `root-main-thread-exit` | 探针自己走完了全部断言（成功） |
| `runner-error` | 探针以非 0 退出，看 `guest:` 行的 `main_status` |

`main_status` 的编码（各探针自己的分段码）：

```
fb    0xaa      = 一个移动事件都没看到（没注入鼠标）
ps2   0x1_3c_04 = 指针侧看到 move，键盘侧零投递（只注入了鼠标）
      0x1_52_03 = sink 看到 press+release，指针侧无位移（只注入了键盘）
com2  0x16e     = 撤销没唤醒等待者，等到期限
```

## 缓存与代价

- 内核 build-inputs 复用 `zero/output/scaffold-results/debug/*/build-inputs` 里最新的那份；
  想强制重建用 `--kernel-rebuild`。
- ones 侧每次都重导 ABI 并重建 bundle（秒级，避免用到陈旧快照）。
- `out/lab/` 已被 `.gitignore` 的 `out/` 挡住，不会进仓库。
