#include "mod.h"
#include "../../user/initcode.h"

#define initcode target_user_initcode
#define initcode_len target_user_initcode_len

// in trampoline.S
extern char trampoline[];

// in swtch.S
extern void swtch(context_t *old, context_t *new);

// in trap/trap_user.c
extern void trap_user_return();

/* ------------本地变量----------- */

// 进程结构体数组 + 第一个用户进程的指针
static proc_t proc_list[N_PROC];
static proc_t *proczero;

// 全局pid + 保护它的锁
static int global_pid;
static spinlock_t pid_lk;

// 保护父子关系、wait 扫描与睡眠条件; 锁序: wait_lk -> PCB 锁
static spinlock_t wait_lk;

/* 获取一个pid */
static int alloc_pid()
{
    int tmp = 0;
    spinlock_acquire(&pid_lk);
    assert(global_pid > 0, "alloc_pid: overflow");
    tmp = global_pid++;
    spinlock_release(&pid_lk);
    return tmp;
}

/* 释放进程锁 + trap_user_return */
static void proc_return()
{
    proc_t *p = myproc();
    assert(p != NULL, "proc_return: no current proc");
    spinlock_release(&p->lk);
    trap_user_return();
}

/* 进程模块初始化 */
void proc_init()
{
    for (int i = 0; i < N_PROC; i++) {
        spinlock_init(&proc_list[i].lk, "proc");
        proc_list[i].state = UNUSED;
    }

    spinlock_init(&pid_lk, "pid_lk");
    spinlock_init(&wait_lk, "wait_lk");
    global_pid = 1;
    proczero = NULL;
}

/* 
    申请一个UNUSED进程结构体(返回时带锁)
    并执行通用的初始化逻辑
*/
proc_t *proc_alloc()
{
    for (int i = 0; i < N_PROC; i++) {
        proc_t *p = &proc_list[i];

        spinlock_acquire(&p->lk);
        if (p->state != UNUSED) {
            spinlock_release(&p->lk);
            continue;
        }

        // 通用初始化: 清零共享字段与资源指针
        p->pid = alloc_pid();
        p->name[0] = '\0';
        p->parent = NULL;
        p->exit_code = 0;
        p->sleep_space = NULL;

        p->pgtbl = NULL;
        p->heap_top = 0;
        p->heap_base = 0;
        p->ustack_npage = 0;
        p->mmap = NULL;
        p->tf = NULL;

        // 内核栈由 kvm_init 预映射, 每个PCB独占一个KSTACK(i)
        p->kstack = KSTACK(i);
        p->ctx.ra = (uint64)proc_return;
        p->ctx.sp = p->kstack + PGSIZE;

        p->state = RUNNABLE;
        return p; // 返回时带锁, 由调用者完成剩余初始化后解锁
    }

    return NULL;
}

/* 
    回收一个进程结构体并释放它包含的资源
    tips: 调用者需要持有进程锁
*/
void proc_free(proc_t *p)
{
    if (p->pgtbl != NULL) {
        // uvm_destroy_pgtbl 会一并释放映射在 TRAPFRAME 的 trapframe 页
        uvm_destroy_pgtbl(p->pgtbl);
    } else if (p->tf != NULL) {
        pmem_free((uint64)p->tf, true);
    }

    while (p->mmap != NULL) {
        mmap_region_t *next = p->mmap->next;
        mmap_region_free(p->mmap);
        p->mmap = next;
    }

    p->pgtbl = NULL;
    p->tf = NULL;
    p->parent = NULL;
    p->exit_code = 0;
    p->sleep_space = NULL;
    p->heap_top = 0;
    p->heap_base = 0;
    p->ustack_npage = 0;

    // 内核栈由 kvm_init 一次性建立, 不随进程回收
    p->state = UNUSED;
}

/* 
    获得一个初始化过的用户页表
    完成trapframe和trampoline的映射
*/
pgtbl_t proc_pgtbl_init(uint64 trapframe)
{
    // 页表页由内核管理, 从内核物理内存区分配
    // pmem_alloc 已经将返回的页面清零
    pgtbl_t pgtbl = (pgtbl_t)pmem_alloc(true);
    assert(pgtbl != 0, "proc_pgtbl_init: no memory for page table");

    // 跳板页只由S-mode执行, 不能设置PTE_U, 否则S-mode反而无法访问
    vm_mappages(pgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

    // trapframe由跳板在S-mode下读写, 同样不能设置PTE_U
    vm_mappages(pgtbl, TRAPFRAME, trapframe, PGSIZE, PTE_R | PTE_W);

    return pgtbl;
}

/*
    第一个用户态进程的创建
    它的代码和数据位于initcode.h的initcode数组

    第一个进程的用户地址空间布局:
    trapoline   (1 page)
    trapframe   (1 page)
    ustack      (1 page)
    .......
                        <--heap_top
    code + data (1 page, 从0地址开始)

    注意: 用用户空间的地址映射需要标记 PTE_U
*/
void proc_make_first()
{
    // proczero 从资源仓库中申请, 通用初始化由 proc_alloc 完成
    proc_t *p = proc_alloc();
    assert(p != 0, "proc_make_first: no free proc");
    proczero = p;

    memmove(p->name, "proczero", 9);

    // trapframe: 内核通过物理地址初始化, 同时会映射到用户页表的TRAPFRAME
    p->tf = (trapframe_t *)pmem_alloc(true);
    assert(p->tf != 0, "proc_make_first: no memory for trapframe");

    // 用户页表: 完成trampoline和trapframe的映射
    p->pgtbl = proc_pgtbl_init((uint64)p->tf);
    assert(p->pgtbl != 0, "proc_make_first: no memory for page table");

    // 用户栈: 一页, 紧邻trapframe下方
    // 注意用户栈需要 PTE_U, 且栈顶位于该页的高地址端(TRAPFRAME)
    p->ustack_npage = 1;
    void *ustack = pmem_alloc(false);
    assert(ustack != 0, "proc_make_first: no memory for user stack");
    vm_mappages(p->pgtbl, TRAPFRAME - PGSIZE, (uint64)ustack,
                PGSIZE, PTE_R | PTE_W | PTE_U);

    // 用户代码段: initcode从0地址开始执行
    assert(initcode_len <= PGSIZE, "proc_make_first: initcode too large");
    void *ucode = pmem_alloc(false);
    assert(ucode != 0, "proc_make_first: no memory for user code");
    memmove(ucode, initcode, initcode_len);
    vm_mappages(p->pgtbl, 0, (uint64)ucode,
                PGSIZE, PTE_R | PTE_W | PTE_X | PTE_U);

    // 堆从代码段之后的地址开始向上增长
    // heap_base 由实际装入的镜像末尾(按页向上对齐)决定, 是 brk 不可跌破的边界
    p->heap_base = ALIGN_UP(initcode_len, PGSIZE);
    p->heap_top = p->heap_base;

    // 尚未建立任何mmap区域
    p->mmap = NULL;

    // 用户态初始现场
    p->tf->user_to_kern_epc = 0;     // 用户程序从0地址开始执行
    p->tf->sp = TRAPFRAME;           // 用户栈顶

    // 内核栈与首次进入调度器的内核上下文
    p->kstack = KSTACK(0);           // 内核栈页的基址
    p->tf->user_to_kern_sp = p->kstack + PGSIZE; // 内核栈顶
    p->ctx.ra = (uint64)proc_return; // 首次被调度时返回到 proc_return
    p->ctx.sp = p->kstack + PGSIZE;

    // proczero 准备就绪, 交给调度器选择; 解锁后由 proc_return 收尾
    p->state = RUNNABLE;
    spinlock_release(&p->lk);
}

/*
    父进程产生子进程
    UNUSED -> RUNNABLE
*/
int proc_fork()
{
    proc_t *parent = myproc();
    proc_t *child = proc_alloc();
    if (child == NULL)
        return -1;

    child->parent = parent;
    memmove(child->name, parent->name, sizeof(child->name));

    // 子进程独立的 trapframe, 内容复制父进程
    child->tf = (trapframe_t *)pmem_alloc(true);
    assert(child->tf != 0, "proc_fork: no memory for trapframe");
    memmove(child->tf, parent->tf, sizeof(trapframe_t));

    // 子进程从 fork 系统调用之后继续执行, 并使用自己的内核栈
    child->tf->user_to_kern_epc += 4;
    child->tf->user_to_kern_sp = child->kstack + PGSIZE;

    // 独立用户页表: 先建立 trampoline/trapframe 映射, 再复制全部用户页
    child->pgtbl = proc_pgtbl_init((uint64)child->tf);
    uvm_copy_pgtbl(parent->pgtbl, child->pgtbl, parent->heap_top,
                   parent->ustack_npage, parent->mmap);

    // mmap 链表节点需要深拷贝
    mmap_region_t **tail = &child->mmap;
    for (mmap_region_t *m = parent->mmap; m != NULL; m = m->next) {
        mmap_region_t *node = mmap_region_alloc();
        assert(node != NULL, "proc_fork: no mmap node");

        node->begin = m->begin;
        node->npages = m->npages;
        node->next = NULL;
        *tail = node;
        tail = &node->next;
    }

    child->heap_base = parent->heap_base;
    child->heap_top = parent->heap_top;
    child->ustack_npage = parent->ustack_npage;

    // fork 在子进程中返回 0
    child->tf->a0 = 0;

    spinlock_release(&child->lk);
    return child->pid;
}

/*
    进程主动放弃CPU控制权
    RUNNING->RUNNABLE
*/
void proc_yield()
{
    proc_t *p = myproc();
    if (p == NULL)
        return;

    spinlock_acquire(&p->lk);
    if (p->state == RUNNING) {
        p->state = RUNNABLE;
        proc_sched();
    }
    spinlock_release(&p->lk);
}

/*
    当父进程退出时, 让它的所有子进程认proczero为父
    因为proczero永不退出, 可以回收子进程的资源
*/
static void proc_reparent(proc_t *parent)
{
    for (int i = 0; i < N_PROC; i++) {
        proc_t *q = &proc_list[i];
        if (q == parent)
            continue;

        spinlock_acquire(&q->lk);
        if (q->state != UNUSED && q->parent == parent)
            q->parent = proczero;
        spinlock_release(&q->lk);
    }
}

/*
    唤醒等待呼叫的进程
    由proc_exit调用
    tips: 调用者需要持有p的进程锁
*/
static void proc_try_wakeup(proc_t *p)
{
    // 调用者不得预先持有 p->lk
    spinlock_acquire(&p->lk);
    if (p->state == SLEEPING && p->sleep_space == p)
        p->state = RUNNABLE;
    spinlock_release(&p->lk);
}

/*
    进程退出
    RUNNING -> ZOMBIE
*/
void proc_exit(int exit_code)
{
    proc_t *p = myproc();
    assert(p != NULL, "proc_exit: no current proc");

    spinlock_acquire(&wait_lk);
    spinlock_acquire(&p->lk);

    // 发布退出状态, 资源由父进程回收
    p->exit_code = exit_code;
    p->state = ZOMBIE;

    // 子进程(包括已成 ZOMBIE 的)过继给 proczero
    proc_reparent(p);

    proc_t *parent = p->parent;
    if (parent != NULL)
        proc_try_wakeup(parent); // 内部获取父锁; 调用者只持有自身锁

    // 调度期间一直持有自身锁, 父进程的 proc_free 会等待它
    spinlock_release(&wait_lk);
    proc_sched();

    panic("proc_exit: proc_sched returned");
}

/*
    父进程等待一个子进程进入ZOMBIE状态
    1. 如果等到: 释放子进程, 返回子进程的pid, 将子进程的退出状态传出到user_addr
    2. 如果发现没孩子: 返回-1
    3. 如果没等到: 父进程进入睡眠状态 
*/
int proc_wait(uint64 user_addr)
{
    proc_t *p = myproc();
    assert(p != NULL, "proc_wait: no current proc");

    spinlock_acquire(&wait_lk);

    for (;;) {
        int have_child = 0;

        for (int i = 0; i < N_PROC; i++) {
            proc_t *q = &proc_list[i];
            if (q == p)
                continue;

            spinlock_acquire(&q->lk);
            if (q->parent == p) {
                have_child = 1;
                if (q->state == ZOMBIE) {
                    int pid = q->pid;
                    int code = q->exit_code;

                    proc_free(q); // 调用者持有 q->lk
                    spinlock_release(&q->lk);
                    spinlock_release(&wait_lk);

                    // wait(0) 合法: 表示不关心退出状态, 不向零地址写回
                    if (user_addr != 0)
                        uvm_copyout(p->pgtbl, user_addr, (uint64)&code, sizeof(int));

                    return pid;
                }
            }
            spinlock_release(&q->lk);
        }

        if (!have_child) {
            spinlock_release(&wait_lk);
            return -1;
        }

        // 有子进程但都未退出: 以自己为等待对象阻塞, 醒来重新扫描
        proc_sleep(p, &wait_lk);
    }
}

/*
    进程等待sleep_space对应的资源, 进入睡眠状态
    RUNNING -> SLEEPING
*/
void proc_sleep(void *sleep_space, spinlock_t *lock)
{
    proc_t *p = myproc();
    assert(p != NULL, "proc_sleep: no current proc");

    // 在同一临界区内记录等待对象与睡眠状态
    spinlock_acquire(&p->lk);
    p->sleep_space = sleep_space;
    p->state = SLEEPING;

    // 条件锁 -> 进程锁交接: 进入调度前放下条件锁
    spinlock_release(lock);
    proc_sched();

    // 被唤醒并重新调度后: 先放进程锁, 再重新持有条件锁并返回给调用者重查
    spinlock_release(&p->lk);
    spinlock_acquire(lock);
}

/*
    唤醒所有等待sleep_space的进程
    SLEEPING -> RUNNABLE
*/
void proc_wakeup(void *sleep_space)
{
    for (int i = 0; i < N_PROC; i++) {
        proc_t *p = &proc_list[i];

        spinlock_acquire(&p->lk);
        if (p->state == SLEEPING && p->sleep_space == sleep_space)
            p->state = RUNNABLE;
        spinlock_release(&p->lk);
    }
}

/* 
    用户进程切换到调度器
    tips: 调用者保证持有当前进程的锁
*/
void proc_sched()
{
    proc_t *p = myproc();
    assert(p != NULL, "proc_sched: no current proc");
    assert(spinlock_holding(&p->lk), "proc_sched: proc lock not held");
    assert(p->state != RUNNING, "proc_sched: state is still RUNNING");

    // 切回调度器; 再次被调度时此函数返回, 且当前进程锁仍被持有
    swtch(&p->ctx, &mycpu()->ctx);
}

/* 
    调度器
    RUNNABLE->RUNNING
*/
void proc_scheduler()
{
    cpu_t *cpu = mycpu();

    for (;;) {
        intr_on();

        for (int i = 0; i < N_PROC; i++) {
            proc_t *p = &proc_list[i];

            spinlock_acquire(&p->lk);
            if (p->state == RUNNABLE) {
                p->state = RUNNING;
                cpu->proc = p;

                // 切入进程; 进程通过 proc_sched 切回后, 锁由调度器释放
                swtch(&cpu->ctx, &p->ctx);

                cpu->proc = NULL;
            }
            spinlock_release(&p->lk);
        }
    }
}