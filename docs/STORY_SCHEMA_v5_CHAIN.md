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
  "type": "fixed",
  "chain_id": "seg_school_faint",
  "chain_role": "entry",
  "t0": 1320,
  "trigger": { "min_world_minutes": 1320 },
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



## 7. 受控链 vs 时间主动触发链（time_triggered）

链入口有两种触发来源，必须区分，否则会互相抢触发：

- **时间主动链**（`time_triggered: true`）：由 `checkTimeTriggers()` 按世界时钟到点主动弹入。
  目前只有 `seg_school_faint`（T0=1320，即 10/27 12:00；世界时钟起点为 10/26 18:00）。
- **受控链**（`time_triggered` 缺省 false）：由 C++ 硬编码（旷工/失业链 `checkAbsenceWarnings()`）
  或剧情选项（夜晚链由 `n_manager_msg` 的选项进入）驱动。它们可以带 t0 / trigger 作声明，
  但**不进时间扫描**，避免被提前抢先触发。

## 8. 全链清单（2026-12-02 迁移完成）

世界时钟起点：`2026-10-26 18:00`（epoch minute = 1080）。所有绝对阈值按此重算。

| 链 id | 结构 | 入口 | 触发方式 | 尾端标记 |
|---|---|---|---|---|
| `seg_prologue` | 链 | n1_entry | 固定链 t0=0（开场→经理消息→夜晚→次日醒来） | `seg_prologue.done` |
| `seg_school_faint` | 链 | n_school_faint_msg | 时间主动 fixed t0=1320（10/27 12:00） | `seg_school_faint.done` |
| `seg_absence_warn1` | 树 | n_mgr_absence_warn1 | C++ 旷工 wm=1200 | `.return` / `.continue` |
| `seg_absence_warn2` | 树 | n_mgr_absence_warn2 | C++ 旷工 wm=2640 | `.return` / `.continue` |
| `seg_fired` | 链 | n_fired_notice | C++ 离职, 依赖 warn2 完成 | `seg_fired.done` |
| `seg_home_reunion` | 链 | n_home_after_fired | C++ 回家时段, 依赖 fired 完成 | `seg_home_reunion.done` |
| `seg_company_resume` | 单节点链(single) | n_company_resume | 地点 company + require_node | `seg_company_resume.done` |

**共享出口拆分**：旷工预警1/2 原先共用 `n_absence_return_company` / `n_absence_continue`
两个空出口节点（无台词，纯跳转）。因一个节点只能归属一条链，已拆成 w1/w2 副本，
各自作为对应预警树的尾端。

**单节点链**：`chain_role:"single"` 表示入口即尾端（如公司入口），自身写尾端标记。


## 9. 开场链与世界 NPC 问候语（2026-12-02）

- **开场固定链 `seg_prologue`**：`n1_entry → n2_rain → n3_origin → n_home_arrival →
  n_housework_memory → n_hair_tie → n_hair_tie_after → n_meal_praise → n_manager_msg →
  n_night_room → n_morning_room → n_open_map`，入口 `t0=0`，尾端 `seg_prologue.done`。
  原先独立的 `seg_night` 已并入该链，不再单独存在。
- **时间起点改为 18:00**：`data/world_clock.json` epoch=2026-10-26 18:00，
  `EngineAdapter.h epochMinute_=1080`；旷工阈值 1200/2640，学校链 T0=1320。
- **世界 NPC 问候语随机化**：`data/world_npcs.json` 新增 `greetings.categories`
  （问路 / 叫卖 / 搭讪 / 推搡 / 求助 / 打招呼）。`sampleWorldNpcs()` 按 NPC `role`
  关键词匹配类别并随机选模板生成 `openingLine`；抵达页选项文字优先显示 `openingLine`，
  不再写「你与 X 搭上话」。合成 chat 节点的 `presentation.narrator` 置空。


## 10. 走出校门固定节点树 seg_school_exit（2026-12-02）

学校链 `seg_school_faint` 的链尾 `n_school_beat_end` 不再 `on_exit:"map"`，
改由 `options[0]`（+65min）衔接到固定树入口 `n_school_walk_out`（14:00）。

```
n_school_walk_out (entry, t0=1200 / 14:00, must_freeform)
  ├─ 选项1「回家吧」/ 关心自由输入 → n_school_care_hand (固定1)
  │                                    └─ default_next → n_school_give_in (固定3)
  └─ 「去医院」自由输入 → n_school_hospital_talk (固定2)
                           ├─ 选项1「好吧」/ 妥协自由输入 → n_school_give_in (固定3)
                           └─ 「不行 / 再去医院」强烈要求 → n_school_insist (固定4)
                                                            └─ 选项1 → n_school_back_off (固定5)
尾标记：n_school_give_in → seg_school_exit.calm；n_school_back_off → seg_school_exit.reluctant
```

- **自由输入对齐**：系统级自由输入由 `intent.must_freeform` 或「有 npc_text + speaker」提供，
  剧本 `options` 只写固定选项，不写「玩家自由输入」字样，避免 UI 出现两个输入框。
- **确定性分支**：C++ 编排层 `isHospitalIntent()` / `isStrongRefuse()` 判定，
  认不准一律走 `n_school_care_hand`（普通台词，不强制分支）。

## 11. 世界时钟基线修正（2026-12-02）

起点 10/26 18:00 = epoch minute 1080。绝对 `world_minutes` 应为：

| 时刻 | world_minutes |
|---|---|
| 10/27 10:00（旷工预警1） | 960 |
| 10/27 12:00（学校链入口） | 1080 |
| 10/27 14:00（走出校门树入口） | 1200 |
| 10/28 10:00（预警2 / 离职） | 2400 |

注意：1202 上午曾把 16:00→18:00 的阈值方向算反（+120），已在本节修正为上述值；
`EngineAdapter.cpp::checkAbsenceWarnings()` 与剧本 `t0/trigger.min_world_minutes` 同步。


## 12. 问候语位置修正与坚持支判定补全（2026-12-02 下午）

- **问候语位置**：抵达页选项始终是作者动作文案（`map_locations.json.explore_options`，
  如「沿着湖边散步」「静待一会」）；NPC 问候语（问路/叫卖/搭讪/推搡/求助/打招呼）
  在玩家点击选项后，由该 NPC 作为 `npc_text` 主动说出（`arrivalType(npcLine)`），
  **不写在选项按钮上**。此前误写进选项文字，已修正。
- **固定2 之后只判一个条件**：`isStrongRefuse()` 为真 → 固定4（她激烈反抗）；
  其余一律默认固定3（妥协），避免两条件都不命中卡死。
  补全口语化坚持表达：拒绝推辞（别听她/不由着她/我说了算…）、
  带她就医意愿（带她去/去看医生/去检查/还是去/去一下…）。
  用户实测原话「还是去一下吧」复测进固定4。
