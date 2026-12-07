# 反思：Makefile 把 `.gdbinit` 当生成物，`make clean` 时误删了被跟踪的文件

## 现象

每次执行 `make clean && make build` 之后，`git status` 都会冒出 `D .gdbinit`，工作区里的 `.gdbinit` 凭空消失；只有再手动恢复，状态才变回干净。

## 原因

`Makefile` 里 `.gdbinit` 是一条**生成规则**：

```make
.gdbinit: .gdbinit.tmpl-riscv
	sed "s/:1234/:$(GDBPORT)/" < $^ > $@

clean:
	rm -rf target
	rm -f .gdbinit
```

它由模板 `sed` 生成，`clean` 自然把它当产物删除。但与此同时，`.gdbinit` 又**被 git 跟踪**（HEAD 中存在该文件）。同一路径既是"生成物"又是"版本库文件"，身份重叠，于是清理动作表现为"删除仓库文件"。

## 影响

- 工作区出现虚假的删除记录，容易误提交，把 `.gdbinit` 从仓库中删掉；
- 模板里的调试端口是硬编码占位值，每次重建都会覆盖用户本地改过的端口；
- 调试流程被噪音干扰，`git status` 不再可信。

## 处理方式

构建完成后从版本库恢复：`git show HEAD:ecnu-oslab-2026-task/.gdbinit > .gdbinit`（或 `git checkout -- .gdbinit`）。本次收尾即按此恢复，最终 `git status` 不再出现 `D .gdbinit`。

## 后续改进

二选一，推荐前者：

1. **让 `.gdbinit` 回归纯生成物**：从 git 移除跟踪并写入 `.gitignore`，仓库只保留 `.gdbinit.tmpl-riscv`；`clean` 删除它就不再产生噪音，端口也每次按 `GDBPORT` 重新生成。
2. 若确需入库，则把 `rm -f .gdbinit` 从 `clean` 中删掉，仅在 `debug` 目标缺文件时才生成，避免覆盖已有文件。

核心原则：**生成物不入库，入库的不当生成物删**。这一条同样适用于 `src/user/initcode.h`（本次已加入 `.gitignore`）。
