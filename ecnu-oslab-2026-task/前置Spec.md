# Lab6 前置 Spec（学生版，C 框架）

本文件供两人小组与 AI 共同使用。先读本分支 `README.md` 和课堂讲义，再读第 1、2 节；只填写第 3 节的 D1–D3，按第 6 节分阶段实现，按第 4、5 节验收。提交材料仍以 `Spec提交模板.md` 为准，不增加提交项。

## 1. 实验目标

把只有一个用户进程的内核扩展为可管理多个进程的系统：创建第一个进程后，调度器从 PCB 数组中选择可运行进程；用户程序可使用 `fork`、`wait`、`exit`、`sleep` 等系统调用；时钟中断促使进程让出 CPU。

本实验不要求设计新的调度算法；使用框架要求的轮转/扫描策略即可。重点是让 AI 实现前先把状态和资源归属讲清楚。

**开始本实验前：**老师分支仍保留前序实验的空函数。先把本组已经验收通过的 Lab5 代码合入当前分支并回归 Lab5 关键测试；确认系统调用和用户虚拟内存正常后，再让 AI 只处理 Lab6 新增任务。不要让 AI 重做全部前序实验。

**继承接口提醒：**合入前序代码时，定义与声明必须一起保留；尤其 Lab5 已把 `uvm_mmap` 的定义和 `mem/method.h` 声明同步改为 `uint64`，不要被当前分支保留的旧 `void` 骨架覆盖。Lab5 如增加了初始堆边界字段，须一并合入，并在创建、fork 复制及回收时正确维护。

## 2. 已有框架与接口

下表中未以 `src/` 开头的源码路径，均相对本分支的 `src/kernel/`。

| 文件 | 接口/对象 |
|---|---|
| `proc/proc.c` | `proc_init`、`proc_alloc`、`proc_fork`、`proc_wait`、`proc_exit`、`proc_yield`、`proc_sleep`、`proc_wakeup`、`proc_scheduler` |
| `proc/type.h` | `proc_t`、`enum proc_state`、PCB 数组、父子关系、sleep space |
| `mem/kvm.c` | 为 `N_PROC` 个进程预先建立彼此独立的 `KSTACK(i)` 内核栈映射 |
| `lock/sleeplock.c` | `sleeplock_acquire/release`；底层使用 `proc_sleep/wakeup` |
| `trap/timer.c` | tick 计数与等待；每 tick 唤醒时钟通道，等待者重查是否到期 |
| `trap/trap_user.c`、`trap/trap_kernel.c` | 用户/内核态时钟中断中的调度触发 |
| `syscall/sysfunc.c` | `sys_fork`、`sys_wait`、`sys_exit`、`sys_sleep`、`sys_getpid` |

`proczero` 是本框架的根进程并保持存活；其他父进程先退出时，所有子进程（包括已经成为 ZOMBIE 的）需要重新交由它负责后续回收。

**阅读依据：**本文是 C 框架的实验增量说明，不是独立于项目的完整实现需求。让 AI 同时阅读本分支 README、头文件、相关源码和测试；骨架中的空函数或临时 `return 0` 不代表正确行为。除本文明确说明的更正外，若材料与真实接口冲突，先记录冲突并向助教确认，不自行改测试或改用其他项目的接口。

### 2.1 关键接口约定

`ctx` 是内核上下文，用于调度切换；trapframe 保存用户寄存器。二者服务于不同的切换，不应混用。

| 接口/对象 | 调用前与调用后的约定 |
|---|---|
| `proc_alloc()` / `proc_free(p)` | 申请成功返回的 PCB 带进程锁；释放函数要求调用者持有目标进程锁。沿调用链检查锁的交接，不能凭习惯重复加锁 |
| `proc_sched()` / `proc_scheduler()` | 前者仅携带当前进程锁切回调度器，调用前状态已不再是 `RUNNING`，不得携带其他自旋锁；后者选择可运行进程并切入。首次进入还要经过本分支的 `proc_return` |
| `proc_sleep(space, lock)` | 调用者带着保护等待条件的锁进入；睡眠、唤醒并恢复运行后，应重新持有该锁并检查条件。`space` 是等待对象标识，不是时长 |
| `proc_wakeup(space)` | 使等待同一对象的进程变为可运行，不保证它立即获得 CPU 或资源 |
| `timer_wait(ntick)` | `ntick` 是要等待的 tick 数，不是绝对截止时刻；每 tick 更新后唤醒时钟通道，等待者在条件锁下重查经过的 ticks，未满继续 sleep；使用已有 M-mode 时钟设施，不重写 `timer_init` |
| `proc_wait(user_addr)` / `sys_wait` | 有僵尸子进程则保存 pid/退出码、回收并返回 pid；`user_addr==0` 合法，表示忽略退出状态，不向零地址写；没有子进程返回 `-1`；有子但未退出则阻塞等待并重查 |

**时钟与锁约束：**用户与内核时钟路径都要处理既有 S-mode 软件中断；仅 CPU-0 更新全局 ticks，各核仍须清除自身 SSIP。只有当前 PCB 非空且处于 `RUNNING` 时才触发 yield，调度器或启动期间不能对空进程 yield。内核 trap 若跨越调度，返回前恢复进入时保存的 `sepc/sstatus`，不能覆盖成其他进程的值。涉及父子关系、退出发布、wait 扫描与唤醒时，必须采用一致的锁保护与取锁顺序；避免父锁→子锁和子锁→父锁互相等待，也避免持有目标锁再调用会重复取该锁的 wakeup。条件锁到进程锁的交接由 `proc_sleep` 完成，不能持有无关自旋锁进入调度。

### 2.2 两种切换、两类现场

阅读图后，在 D1 中补全进程状态变化，在 D3 中解释睡眠为什么不能丢失唤醒。

```text
用户程序 ← 用户寄存器/trapframe → 本进程的内核执行路径
                                   ↕ ctx + 独立内核栈
                                 调度器
                                   ↕ 另一进程的 ctx
                              另一进程的内核执行路径
```

本实验不增加文件描述符、cwd 或 ELF 装载，也不设计优先级调度。学生应理解锁与状态的关系，不要求手写 `swtch.S`。

## 3. 小组需要补全的 Spec 决策

只修改本节的六个“学生填写”区域，保留问题和其他章节。每题可用 3–6 条短句、小表或箭头图作答，不设字数下限；复杂问题按下面子问题分点写，不必凑成一大段。写清处理条件、结果和理由，并在第二个填写区选一个相关失败现象及验证方法；无需每个子问题另做一份测试。

### D1：最小状态机

**问题：**

1. 画出规定的七条状态转换：`UNUSED→RUNNABLE→RUNNING`、`RUNNING→RUNNABLE/SLEEPING/ZOMBIE`、`SLEEPING→RUNNABLE`、`ZOMBIE→UNUSED`。
2. 给每条箭头标一个触发函数或事件，并说明一个不能发生的调度选择。
3. 解释每个 PCB 为什么必须使用唯一且已映射的 `KSTACK(i)`。

**本组决策（学生填写，可使用 Mermaid 或文字箭头）：**

- UNUSED → RUNNABLE：`proc_alloc` 完成通用初始化，由 `proc_make_first` / `proc_fork` 置为 RUNNABLE。
- RUNNABLE → RUNNING：`proc_scheduler` 选中并在切入前置 RUNNING；RUNNING → RUNNABLE：`proc_yield` 交回 `proc_sched`（时钟中断或主动让出）。
- RUNNING → SLEEPING：`proc_sleep(space, lock)` 在持锁检查条件后原子入睡；SLEEPING → RUNNABLE：`proc_wakeup` / `proc_try_wakeup` 按 `sleep_space` 唤醒。
- RUNNING → ZOMBIE：`proc_exit` 保存 `exit_code` 并发布僵尸；ZOMBIE → UNUSED：`proc_wait` 持子进程锁取走 pid/退出码后 `proc_free`。
- 不能发生的调度选择：调度器选中非 RUNNABLE 的 PCB（尤其 ZOMBIE / SLEEPING，或正被另一 CPU 运行的 RUNNING），以及对 `cpu->proc == NULL` 执行 yield / 调度。
- 每个 PCB 绑定唯一且已映射的 `KSTACK(i)`：`ctx.sp` 与 `trapframe.user_to_kern_sp` 都指向它；共享内核栈会在 `swtch` 后覆盖另一进程的调用帧和返回地址。

**非法转换、失败现象与验证方法（学生填写）：**

- 非法转换：SLEEPING → RUNNING、ZOMBIE → RUNNING、UNUSED → RUNNING（必须经过 RUNNABLE）。
- 失败现象：调度到 ZOMBIE 会让已 exit 的进程重新使用内核栈/ctx；
  共享 KSTACK 时切回时返回地址被覆盖，表现为随机 panic 或跳飞到错误 PC。
- 验证：在 `proc_scheduler` 切换前 `state == RUNNABLE`；
  官方测试 2 的 level-1/2/3 输出计数为 1/2/4；
  回收全部子进程后再次 `wait` 返回 `-1`。

### D2：fork/exit/wait

**问题：**

1. 写出 fork 成功时父、子的返回值，并说明哪些用户资源不能直接共享。
2. 用三行分别说明 wait 遇到“有僵尸”“有子但未退出”“没有子”时的处理。
3. 解释为什么 exit 后先保留 ZOMBIE；父进程先退出时，其子进程由谁负责回收。

**本组决策（学生填写）：**

- fork 成功：父进程得到子进程 pid（>0），子进程返回 0；失败返回 -1。
- 不能直接共享：用户私有的代码/堆/栈/mmap 物理页、trapframe、mmap 链表节点、内核栈与 ctx 都必须独立（页表用 `uvm_copy_pgtbl` 复制，mmap 链深拷贝）。
- wait 三行：有僵尸 → 保存 pid/退出码，`user_addr != 0` 才写回，`proc_free` 后返回 pid；有子但未退出 → 以自己为等待对象 `proc_sleep` 阻塞，醒来重扫；没有子 → 返回 -1。
- exit 后先保留 ZOMBIE：进程无法回收仍在使用的内核栈/ctx/trapframe，只能由父进程 wait 代为释放；父进程先退出时，其子进程（含 ZOMBIE）reparent 给永不退出的 `proczero` 回收。

**资源归属、失败现象与验证方法（学生填写）：**

- 归属：pgtbl / tf / mmap / kstack 归 PCB 所有；exit 只发布 ZOMBIE 与 exit_code，不释放资源；wait 持子进程锁完成回收；reparent 只改 parent 指针，不搬移资源。
- 锁序：统一“`wait_lk` → PCB 锁”，任何路径不得反向。wait 持 `wait_lk` 扫描、短暂取子锁读取状态并在持子锁时 `proc_free`，无僵尸时以父进程为等待对象执行 `proc_sleep(父, &wait_lk)`（`wait_lk` 与进程锁是两把不同的锁，由 `proc_sleep` 完成条件锁→进程锁交接）；exit 持 `wait_lk` 与自身锁发布 ZOMBIE 并 reparent，再在释放 `wait_lk` 前取父锁调用 `proc_try_wakeup`；wakeup 内部自行获取目标锁，调用者不得预先持有目标锁，避免成环与重复加锁。
- 失败现象：wait 永不返回（等待对象或唤醒时序错）、重复回收（double free）、子进程写坏父进程内存。
- 验证：官方测试 3 子进程 `exit(1234)` 后父进程打印 good boy；`wait(0)` 不向零地址写回；父子改写同一用户变量互不影响（自测项）。

### D3：sleep/wakeup

**问题：**

1. 说明 `sleep_space` 的含义，分别指出 wait、sys_sleep、睡眠锁在等待什么对象。
2. 用三步描述一次“检查条件后、正式入睡前发生唤醒”的错误时序。
3. 说明持锁进入睡眠、恢复后重查条件的必要性；不要求手写完整锁交接代码。

**本组决策（学生填写）：**

- `sleep_space` 是等待对象/资源标识：wait 用父进程 PCB 指针，`sys_sleep` 用系统时钟 `sys_timer` 的地址，sleeplock 用锁自身地址。
- 错误时序三步：1. 检查条件失败（无僵尸/锁被占）；
              2. 释放条件锁之后、真正置 SLEEPING 之前，另一 CPU 满足条件并调用 `proc_wakeup`；3. 唤醒先于入睡，之后再无人唤醒 → 丢失唤醒，永久阻塞。
- 因此必须持条件锁进入 `proc_sleep`，由它原子完成“置 SLEEPING + 条件锁→进程锁交接 + `proc_sched`”；恢复运行后重新持有条件锁并循环重查条件，不能只睡一次。

**丢失唤醒风险与验证方法（学生填写）：**

- 风险点：检查条件与置 SLEEPING 不在同一临界区；唤醒只改状态却不匹配 `sleep_space`；`sys_sleep` 在 tick 边界丢一次唤醒后未重查。
- 失败现象：wait 永不返回、sleep 提前返回或永久睡死、sleeplock 等待者不再被唤醒。
- 验证：官方测试 4 用 `timer_get_ticks()` 记录 sleep 前后差值 ≥ 请求 tick；wait 在“有子未退出”时进入 SLEEPING 而非 RUNNABLE 忙转；两进程争用同一 sleeplock，确认等待者阻塞且临界区互斥（自测项）。

你可以让 AI 写状态切换代码，但必须用 D1–D3 审查：不能调度 ZOMBIE、不能让 exit 的进程自行释放仍在使用的上下文、不能在检查条件和进入睡眠之间丢失唤醒。

## 4. 官方测试与提交证据

1. `official-test-1.png`：hello world。
2. `official-test-2.png`：fork tree。
3. `official-test-3.png`：fork/exit/wait/mmap 生命周期。
4. `official-test-4.png`：sleep/wakeup。

自主测试可从以下检查中选一项，不增加提交文件：父子分别改写同一用户变量并检查互不影响；所有孩子回收后再次 wait 应返回 `-1`；用内核 `timer_get_ticks()` 的临时记录确认 sleep 前后差值至少为请求 tick 数；让两个进程争用同一 sleeplock，检查等待者阻塞且临界区互斥。说明它验证 D1/D2/D3 的哪个条件。官方测试 4 中 `wait(0)` 必须成功；仅有输出先后关系不能证明睡满了指定时间，也不能证明睡眠锁正确。

## 5. AI 审查清单

- 是否只从 `RUNNABLE` 状态选择进程？
- 子进程是否拥有独立页表、trapframe、用户内存和 mmap 链？
- 父进程回收 ZOMBIE 前，是否保存 pid/exit 状态；`wait(0)` 是否跳过状态写回，无子进程是否返回 `-1`？
- wait/sleep 是否把等待对象与状态记录在同一临界区？
- sleeplock 竞争失败时是否通过 `proc_sleep` 阻塞，并在醒来后重查锁状态？
- 调度时是否仅持当前进程锁，父子/唤醒路径是否使用一致锁序；内核时钟路径是否跳过空进程并恢复 `sepc/sstatus`？

## 6. AI 实施与调试

### 6.1 按依赖分阶段实现

开始编码前，让 AI 列出本阶段要修改的 TODO、调用依赖和测试入口，并解释如何遵守本组 D1–D3。AI 可以读取整个当前分支来检查依赖；修改范围以当前阶段为主，确需联动的文件应说明原因。不要只给孤立函数，也不要让 AI 一次重做全部前序实验。

| 阶段 | 本轮实现与依赖 | 检查点 |
|---|---|---|
| 1. 首进程与调度 | PCB/锁初始化、独立内核栈、alloc、proc_return、sched/scheduler/yield；处理实际会发生的时钟路径 | 官方测试 1 |
| 2. 阻塞与生命周期 | 把 sleep/wakeup、fork、exit、wait、reparent、资源回收作为相互依赖的一组完成；不能留下空的 sleep 就要求 wait 通过 | 官方测试 2、3 |
| 3. 计时与睡眠锁 | 接通 timer_wait/update、sys_sleep 与 sleeplock，检查等待对象和锁协议 | 官方测试 4，再回归测试 2、3 |

| 现象 | 先查什么 |
|---|---|
| wait 永不返回 | parent 关系、ZOMBIE 发布、等待对象与唤醒时序 |
| 睡眠后 CPU 仍忙转 | 是否真正经过 `proc_sleep/proc_sched` 而非循环查询 |
| 多进程时随机崩溃 | 内核栈是否独立、私有用户页是否独立、回收时机 |

### 6.2 测试失败后怎样修订

先记录失败命令、关键输出和预期结果，再区分原因：

- 环境或构建错误：先检查工具链、路径和测试切换，不为此修改 D1–D3。
- 前序实验回归或依赖未完成：先修复前序功能或补齐当前阶段的调用依赖。
- D1–D3 与 README/框架事实冲突或遗漏关键条件：先修改对应决策，再让 AI 调整实现。
- D1–D3 正确但代码没有遵守：让 AI 修代码，不把正确的 Spec 改成迁就错误实现的说法。

暂时无法判断时，让 AI 对照“决策原文、相关代码、失败输出”提出可验证的原因，一次验证一个。保留测试与断言；按 README 切换测试程序、参数或指定调试配置是允许的，删断言、改预期输出或伪造结果不是验收。

已有提交模板要求的协作摘要与反思即可记录这些判断，不另交长篇日志。
