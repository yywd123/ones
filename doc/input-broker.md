# 输入分发：方向与"现在不做"的边界

状态：`PROPOSED`，等第二个输入源出现再动。

当前实现只覆盖 PS/2（`drivers/ps2/src/`）。这份笔记定的是**将来接 USB HID / virtio-input
时不重做一遍**的形状，以及为什么现在不提前搭出来。

---

## 结论先行

- **要做**一个用户态的输入分发进程（下面叫 broker）。
- **不做**内核里的 input class / evdev / uinput。内核只做资源仲裁；keycode、能力表、
  LED 状态这些设备语义留在用户态。
- **码空间**用 HID usage（Keyboard/Keypad page 0x07）。PS/2 的 Set 2 → HID 映射表
  写一次；USB 与 virtio-input 本来就落在这个空间附近。

---

## 分层

```
驱动（PS/2 / USB HID / virtio-input）  设备专属：分帧、错误恢复、typematic
        │  归一化事件 + 能力表
        ▼
broker（用户态进程）                   按下的键状态、能力查询、多客户端 fanout、
        │                              attach 时的状态重放、虚拟源注入
        ▼  每个客户端一条 endpoint
消费者（面板 / shell / Doom）          只认归一化码，不关心设备来自哪
```

**内核的角色只有两条**：把设备资源交给驱动/broker（resource grant），以及在撤销时让
持有者看到（`REVOKED` 唤醒）。内核不认识"键盘""按键""LED"。

---

## uinput 给了什么，我们各要哪一半

uinput/evdev 的能力可以拆成四块，只有一块是内核必须提供的：

| 能力 | Linux 在哪 | 我们要不要 | 放在哪 |
|---|---|---|---|
| 统一事件协议（type/code/value） | 内核 | 要 | 已有：`ones_ps2_event_t`（kind/code/flags + dx/dy） |
| 多读者分发 | 内核 | 要 | broker |
| 能力描述（EVIOCGBIT） | 内核 | 要 | broker 的 describe 调用 |
| 虚拟设备注入 | 内核（uinput） | 要 | broker 多一个"虚拟源" |

也就是说：**除了"谁能访问设备"由内核管，其余全在 broker**。

---

## 归一化事件

沿用现在的记录形状，只把 `code` 的语义从 Set 2 换成 HID usage：

```
kind        KEY / POINTER（将来：ABSOLUTE、TOUCH…）
code        KEY: HID usage（0x04 = 'a'）；POINTER: 按钮位
flags       PRESSED、SYNTHESIZED（交付失败后补发的 release）
sequence    每个源自己递增，客户端只用它看"有没有丢"
dx/dy       指针位移（相对）；绝对设备将来加 kind，不改已有字段
```

**不放进事件的三样**，以及为什么：

- 字符：布局相关，属于消费者/合成器（我们暂时只有 US 布局）
- 重复键：由 typematic 产生，驱动或 broker 决定，消费者只收事件
- 时间戳：现在没有记账机制，填一个没意义的数比不给更糟（这条在 IRQ 投递记录上
  已经用过一次同一个理由）

---

## 状态与重放

broker 持有"当前按下的键"这张表，原因与现在 `keyboard.c` 里的
`delivered[]` + `unreliable` + `resync()` 完全同构：**交付失败后客户端可能以为某个键
还按着**。现在这段逻辑在驱动里，broker 落地时应该上移到 broker——它是"谁掌握状态
谁负责一致性"的问题，不是设备问题。

客户端中途 attach：broker 先把它该知道的状态重放一遍（哪些键按着、指针位置、
按钮位），再开始送增量。这和现在"交付失败先补发 synthesized release"是同一条纪律的
两个方向。

---

## 虚拟源（对应 uinput）

broker 支持一个"注入"源：任何持有相应 grant 的进程都可以往里写归一化事件。
用途：

- 测试：不依赖 QEMU 注入，直接喂事件
- 组合：把两个物理设备合成一个逻辑设备
- 将来的远程输入

它是用户态机制，不需要内核改动——这也是我们比 Linux 省事的地方。

---

## 为什么现在不做

三条理由，都是我们已经用过的判据：

1. **只有一个实现**。今天只有 PS/2。为一个实现搭抽象，得到的是"只有一种形状的接口"
   —— `tools/lab.py` 被砍掉就是这个原因。
2. **码空间换了要改消费者**。HID usage 与 Set 2 不同（'a' 从 0x1C 变 0x04），
   现在换只是在给面板换显示，将来换是给三个消费者一起换——有第二个源时一起做更划算。
3. **broker 是新故障域**。它要能被重启、要有代际、要能声明它代理哪些设备；
   这些在 registry 与 grant 落稳之后再谈，成本低得多。

## 触发条件（满足任一就开工）

- 第二个真实输入源开始实现（USB HID 或 virtio-input）；
- 出现第二个需要键盘事件的消费者（shell 或 Doom 之类的应用）；
- 需要绝对坐标设备（tablet/touchscreen）——那时"指针"这个 kind 要扩，broker 正好是
  唯一需要改的地方。

## 开工时的第一步（避免又搭空架子）

> 2027-01-01：第二个真实输入源（USB HID）已落地，映射表第一步已实现：
> `drivers/ps2/src/keymap_set2_to_hid.c` 把 Set 2 make code 转成 HID usage，
> PS/2 keyboard 事件与 USB HID `boot_keyboard` 现在共用 HID usage 码空间；
> 通用 broker 进程尚未实现；xHCI probe 里已有最小 broker 进程，状态机已抽到
> `drivers/input/src/input_broker.{h,c}`，跨驱动事件记录见
> `drivers/input/src/input_event.h`（24 字节）；PS/2 的 `ones_ps2_event_t`
> 已改为该记录的 typedef 别名，USB HID 与 PS/2 共享同一线格式定义。

先做**映射表与对拍照**，不做抽象：

```
keymap_set2_to_hid.c    Set 2 码 → HID usage（~110 条）
host 用例：同一次按键，经两个源的路径产出的 usage 必须一致
```

映射表 + 对拍照立住之后，broker 才有第二个实现可以参照；在那之前，PS/2 驱动保持
现在的形状（设备分帧 + 事件记录），不要为"将来可能要 broker"加间接层。
