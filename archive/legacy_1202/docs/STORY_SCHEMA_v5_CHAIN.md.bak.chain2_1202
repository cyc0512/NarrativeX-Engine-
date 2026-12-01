# FluidStory 剧本 Schema v5 —— 链/树模型与世界时钟 T0 准入

> 2026-12-01 架构重订。v4 的节点锚点语义（`init_after` / `insert_at`）已废弃，
> 本文是现行规范。v4 文档 `STORY_SCHEMA_v4.md` 保留作历史对照，不再适用。

## 0. 一句话结论

剧情不再是一堆散装节点，而是**链 / 树**；每条链只有一个入口，入口用世界时钟
`T0` 决定"何时进门"，走到尾端写一个完成标记，这个标记成为下一条链的触发条件。

## 1. 三层结构

```
剧情单元（链 / 树）  = 一次不可中断的演出事务
  ├─ 入口 entry      : 携带 type + t0 + trigger，决定"何时开始"
  ├─ 链内 step       : 剧情文本，顺延抵达，不参与任何准入判定
  └─ 尾端 tail       : 写 tail_mark 完成标记，决定"下一条链能否开始"
```

- **链（chain）**：一条直线，一个尾端，一个完成标记（布尔）。
- **树（tree）**：有分支，多个尾端，每个分支各写一个标记。
  "走完一棵树 = 走了哪一支"，不是布尔。

## 2. 三种类型 = 世界时钟 T0 轴线

`type` 只写在链入口；链内节点继承但不判定。判定轴是 `GameState::world_minutes`。

| type | 准入时机（相对 T0） | 错过后 |
|---|---|---|
| `fixed` | T0 当刻，或 `[T0, T0+fixed_window]` 窗口内 | 过期作废，不再复用 |
| `dynamic` | T0 及之后，满足条件即触发 | 未触发进"库"待命，之后随时可触发 |
| `preposable` | T0 之前的任意时刻，满足条件可插入 | 到点后不再前置 |

## 3. 剧本写法

### 3.1 链入口

```json
"n_school_faint_msg": {
  "type": "dynamic",
  "chain_id": "seg_school_faint",
  "chain_role": "entry",
  "t0": 1200,
  "trigger": { "min_world_minutes": 1200 },
  "options": [{ "text": "（赶往学校）", "next": "n_school_arrive", "advance_minutes": 30 }]
}
```

### 3.2 链内节点与尾端

```json
"n_school_arrive": { "chain_id": "seg_school_faint", "chain_role": "step", ... },
"n_school_beat_end": {
  "chain_id": "seg_school_faint",
  "chain_role": "tail",
  "tail_mark": "seg_school_faint.done",
  "on_exit": "map"
}
```

### 3.3 关联链（依赖前一条链的完成）

```json
"trigger": {
  "require_chains": ["seg_school_faint.done"],
  "require_chains_any": ["seg_a.branch_left", "seg_a.branch_right"]
}
```

- `require_chains`：全部完成才触发。
- `require_chains_any`：完成任一分支即触发（用于树的分支汇合）。
- 完成标记存在存档 `state_json.tags`，命名空间 `chain_done:<mark>`。

## 4. 时间怎么走

- **链内每一步照常计时**：选项 `advance_minutes` > 节点 `time_cost` > 同场景 +5 / 换幕 +30。
- **链锁定的是"跳转"，不是"时间"**：进入链后玩家不能触发其他链、动态节点、世界 NPC 支线；
  只能沿当前链走到尾端。地点锁（`segment_lock_map`）是独立选项，默认不锁。

## 5. lint 不变量

1. 每条链有且仅有一个 `chain_role:"entry"` 节点，且必须声明 `t0`。
2. 每条链至少有一个 `chain_role:"tail"` 节点。
3. `tail` 节点必须声明 `tail_mark`；非 `tail` 节点不得声明 `tail_mark`。
4. 声明 `chain_id` 的节点必须有 `chain_role`（entry / step / tail）。
5. `fixed` 入口的 `fixed_window` 不得为非法值。
6. 禁止回退：节点指向的目标时间线不得早于自身。

## 6. 内核改动对照

| 文件 | v5 改动 |
|---|---|
| `NodeModel.hpp` | `NodeType` 语义改为 T0 轴线；`TriggerCondition` 增 `require_chains(_any)`；`NodeSpec` 增 `t0/fixed_window/chain_id/chain_role/tail_mark`；`Catalog` 增链索引 `entry_by_chain/tails_by_chain/chain_ids`；`init_after/insert_at` 标记废弃 |
| `StoryLoader.hpp` | 解析新字段；lint 改为链结构校验；`finalize_chains()` |
| `Frontier.hpp` | 删除锚点闸门；链内节点直通、入口按 T0 判定；候选池只放入口；新增 `ChainExpired/ChainWindow` |
| `EngineAdapter.cpp` | `markChainCompleteIfTail()` 在尾端写完成标记；`checkTimeTriggers()` 只认链入口 |
