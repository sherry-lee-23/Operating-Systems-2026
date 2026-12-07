# Lab5 AI 协作摘要（prompts.md）

> 记录本实验中最关键的三次人机协作。格式：提示词要点 / AI 发现或动作 / 我的决策 / 结果 / 教训。
> 所有结论均来自本仓库代码与运行日志，未虚构对话。

---

## 协作 1：Lab4 基线回归验证与补桩（发现 -Werror 阻断）

- **提示词要点**
  - 先让 Lab5 骨架在 `-Wall -Werror` 下编译通过，再谈实现；只允许为尚未实现的函数补**最简返回值**，不写业务逻辑、不初始化。
  - 编出 `kernel-qemu.elf` 后跑一次 QEMU，确认 `proczero: hello world`，以此证明 Lab4 基线没有回归。

- **AI 发现或动作**
  - 首次构建被 `-Werror` 拦下：`mmap_region_alloc`、`uvm_mmap_find`、`uvm_heap_grow/ungrow`、`uvm_ustack_grow` 等空函数体触发 `-Wreturn-type`；补桩后又出现 `-Wunused-function`（`mmap_merge`、`copy_range` 等尚无调用者）。
  - 按注释语义补桩而非一律返回 0：`uvm_ustack_grow` 注释写明"失败返回 -1"，故补 `(uint64)-1`；返回地址/NULL 的补 `0`/`NULL`。
  - 对"暂时无调用者"的辅助函数，把候选方案（改调用方 / 加属性 / 忽略）交给用户拍板。

- **我的决策**
  - 选 `__attribute__((unused))`：只改声明行，不改逻辑、不伪造调用方，避免为了压警告而提前塞进半成品调用链。

- **结果**
  - `make clean && make build` 成功；QEMU 输出 `cpu 0/1 is booting!`、`cpu 0/1: trap enabled`、`proczero: hello world`（Lab4 基线截图见 [image.png](image.png)）。

- **教训**
  - 骨架签名不等于语义，补返回值前必须先读注释/任务书；`-Wunused-function` 的正确归宿是"按依赖顺序把调用者实现出来"，而不是长期用属性压制。

---

## 协作 2：阶段 2 堆栈 与 阶段 4 mmap 实现（骨架签名与任务书不一致）

- **提示词要点**
  - 按依赖分阶段实现：先 `sys_brk` + `uvm_heap_grow/ungrow`，再 `sys_mmap/munmap`。
  - 明确要求：`brk` 的下界只能用不可变的初始边界，不能用 `USER_BASE`，也不能用已变化的 `heap_top` 反推。
  - 遇到骨架签名与任务书不一致时，先指出再改，不要默默将就。

- **AI 发现或动作**
  - 发现骨架里 `mem/method.h` 和 `uvm.c` 的 `uvm_mmap` 是 `void`，但任务 4 要求把"自动选中的起始地址"返回给用户 —— 必须同步把声明与定义改成 `uint64`，否则 `sys_mmap` 无法返回地址。
  - 为 `proc_t` 增加 `heap_base`（Lab6 fork/exec 需继承或重设），在 `proc_make_first()` 用 `ALIGN_UP(initcode_len, PGSIZE)` 设置，并令 `heap_top = heap_base`；用户页统一 `pmem_alloc(false)`。
  - 堆：grow 只映射新跨入的整页 `[ALIGN_UP(cur), ALIGN_UP(new))`，返回**未对齐**的 `new_heap_top` 以保留字节语义；ungrow 从 `ALIGN_UP(new_top)` 释放到 `ALIGN_UP(cur_top)`，避免误释放仍被使用的当前页。
  - mmap：`mmap_init()` 放在 CPU0 的全局初始化段且早于任何节点申请；`uvm_mmap_find` 在**所有返回路径**上正确写出 `p_last/p_tmp`（无前驱/后继置 `NULL`），供 `uvm_mmap` 做合并/插入。

- **我的决策**
  - 接受 `void → uint64` 的签名变更，并同步头文件与调用方；`brk` 只与 `heap_base` 比较；测试一律先 `brk(0)` 查询再构造地址，不写死常量。

- **结果**
  - 测试 2（堆伸缩/查询）与测试 4（mmap/munmap）通过；串口可对照 `sys_brk: query/grow to/shrink to` 与 `sys_mmap: begin/npages/ret` 调试输出（官方测试 2、4 截图）。

- **教训**
  - 骨架是提示不是契约：与任务书冲突时以任务书为准，并同步"定义 + 声明 + 调用点"三处；页分配要区分用户页（`false`）与页表/内核页（`true`）。

---

## 协作 3：阶段 5 页表复制与边界测试设计

- **提示词要点**
  - 实现 `uvm_destroy_pgtbl`（递归销毁）与 `uvm_copy_pgtbl`（深拷贝，排除 trapframe/trampoline）。
  - 设计一个可截图、结论可判定的**边界自测**：验证 D2 契约"`new_heap_top < heap_base` 必须被拒绝"。

- **AI 发现或动作**
  - 销毁：递归三级页表，用 `PTE_CHECK` 区分"页表页/叶子页"；trapframe 每进程私有但来自内核物理区，按 `pmem_free(pa, true)` 释放；trampoline 与内核共享，只解映射不释放；最后释放根页表页。
  - 复制：`copy_user_pages` 递归遍历，遇到 `TRAPFRAME`/`TRAMPOLINE` 直接跳过，其余交给 `copy_range` 逐页 `pmem_alloc(false)` + `memmove` + 沿用旧 PTE 的 flags 映射，实现深拷贝。
  - 边界测试踩坑：实测 `heap_base = 0x1000`，此时 `brk(base - PGSIZE) == brk(0)`，会命中本实现的"`brk(0)` 查询哨兵"并返回堆顶而非 `-1`，测试会假通过。修正为：`bad = base - PGSIZE; if (bad == 0) bad = base - 1;`。
  - 同时澄清证据强度：`0xfff` 与 `heap_top` 同属第 0 页，`uvm_heap_ungrow` 的释放区间为空，故本用例的**契约证据是"返回 -1 且 heap_top 不变"**，后续 ecall 只证明代码/数据页未被破坏。

- **我的决策**
  - 保留内核侧 `brk(0)=查询` 的既有语义，不为测试去改约定；改在测试侧规避哨兵冲突，并把该陷阱写进 `tests/self-test.md`。

- **结果**
  - 串口输出：`sys_brk: invalid heap_top = 0x...0fff`、第二次 `query heap_top = 0x1000`（拒绝无副作用）、`sys_copyin: 1 2 3 4 5`、`sys_copyinstr: still alive`（截图 `tests/self-test.png`）。

- **教训**
  - 设计边界值时，先排查"哨兵值/特殊输入"是否与边界值重合；语义断言（test oracle）要能由返回值单独证明，不能把"没有崩溃"当作唯一证据。
