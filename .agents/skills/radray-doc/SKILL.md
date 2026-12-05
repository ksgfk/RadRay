---
name: radray-doc
description: 仅在用户显式调用 /radray-doc 或明确点名整理 docs/history/ 历史目录时使用；禁止自动触发或主动提议。
disable-model-invocation: true
---

# RadRay 历史记录归档

本技能仅用于管理 `docs/history/` 及其目录索引 `docs/history/README.md`。

- 按用户要求将计划、设计快照、实验或验收记录写入 `docs/history/`，并同步更新 `docs/history/README.md` 中的目录条目。
- 已有历史记录与附件默认保持原样，除非用户明确要求修改或删除。
- 不对仓库做任何文档规范检查，不维护 `docs/history/` 以外的文档目录。
