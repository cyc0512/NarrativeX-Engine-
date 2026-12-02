// ---------------------------------------------------------------------------
//  NarrativeX Engine :: nx/NodeModel.hpp
//  动态节点模型 + 剧本目录 + 倒排索引。
// ---------------------------------------------------------------------------
#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Condition.hpp"
#include "GameState.hpp"
#include "Types.hpp"

namespace nx {

enum class NodeKind {
    Scripted,     // 作者编排的主线
    Scene,        //普通的演出/过场节点
    Emergent,     // 由隐藏状态动态涌现
    Redemption,   // 被后向指针挽回的旧事件
    Ending,       // 结局 / 主线收束
    Fallback,     // 兜底闲聊，防死锁
};

// 1201 重订：节点三分类 = 链/树的「准入方式」，由链入口携带、链内继承但不参与判定。
// 三种类型以世界时钟基准 T0（世界分钟）切成一条完整轴线：
//   - Fixed       固定链：仅在 T0（或 T0 时间窗）触发；窗口过去后该链作废，不再复用。
//   - Dynamic     动态链：T0 及之后满足条件即触发；未触发的链进「库」待命，之后随时可触发。
//   - Preposable  可前置链：T0 之前的任意时刻满足条件即可插入；到点后不再前置。
// 判定轴是世界时钟（GameState::world_minutes），不再是节点锚点。
// 注意：type 只写在链/树入口节点上；链内节点虽保留该字段，但一律不参与准入判定。
enum class NodeType {
    Fixed,
    Dynamic,
    Preposable
};

inline const char* node_type_name(NodeType t) noexcept {
    switch (t) {
        case NodeType::Fixed:      return "fixed";
        case NodeType::Dynamic:    return "dynamic";
        case NodeType::Preposable: return "preposable";
    }
    return "unknown";
}

inline int bucket_of(NodeKind k) noexcept {
    switch (k) {
        case NodeKind::Ending:     return 40;
        case NodeKind::Scripted:   return 30;
        case NodeKind::Redemption: return 20;
        case NodeKind::Scene:      return 15;
        case NodeKind::Emergent:   return 10;
        case NodeKind::Fallback:   return 0;
    }
    return 0;
}

inline const char* kind_name(NodeKind k) noexcept {
    switch (k) {
        case NodeKind::Scripted:   return "scripted";
        case NodeKind::Scene:      return "scene"; 
        case NodeKind::Emergent:   return "emergent";
        case NodeKind::Redemption: return "redemption";
        case NodeKind::Ending:     return "ending";
        case NodeKind::Fallback:   return "fallback";
    }
    return "unknown";
}

struct OptionDef {
    std::string text;
    NodeId next;
    // v7：作者显式指定「点这个选项后时间前进多少分钟」；-1 = 沿用 world_clock 规则。
    // 节点级 time_cost 是「进入目标节点」的代价，这里是「玩家选了哪条路」的代价，
    // 两者冲突时选项级优先（更贴近玩家动作）。
    int advance_minutes = -1;
};

struct RedeemVariant {
    bool has = false;
    std::string narrator, npc_text, npc_state;
};

struct Effects {
    std::vector<TagId> add_tags, remove_tags;
    std::vector<ItemId> add_items, remove_items;
    double affinity_delta = 0.0;
    std::string set_phase;              
    std::string summary_hint;
    int violation_delta = 0;              // 进入该节点时 violation_count 增量（脚本确定性违规）
};

struct IntentHint {
    std::string description;                 
    std::vector<std::string> keywords;       
    std::vector<std::string> examples;       
    std::vector<std::string> negatives;      
    bool must_freeform = false;              
};

// 👇 新增：动态调度触发条件结构体
// 用于声明某个隐藏节点在什么苛刻条件下可以被提前或重新拉入当前时间线
struct TriggerCondition {
    std::vector<TagId> tags_all;    // 必须同时拥有的标签
    std::vector<TagId> tags_any;    // 只需拥有其中之一的标签
    int min_step = 0;               // 时间线游标门槛 (seq 必须 >= min_step)
    NodeId require_node = "";       // 必须曾经去过的节点
    std::string required_phase = "";// 必须处于的阶段 (如 "night")
    int violation_count = 0;    // 要求 st.violation_count >= 此值（0 表示不考核）
    int min_world_minutes = -1; // 绝对世界时钟下限；-1=不考核
    int max_world_minutes = -1; // 绝对世界时钟上限；-1=不考核

    // 1201 重订：链完成标记依赖。替代此前散落的 require_node 硬编码跳转。
    // 链写完尾端标记 <chain_id>.done，树写各支 <chain_id>.<branch>。
    std::vector<std::string> require_chains;      // 必须全部完成
    std::vector<std::string> require_chains_any;  // 只需完成其中之一
};

struct NodeSpec {
    NodeId id;
    NodeKind kind = NodeKind::Scripted;
    bool terminal = false;

    std::string narrator, npc_text, npc_state, hint;
    std::string speaker = "木子因";   // 逻辑说话人：木子因/老板/客户/经理…（进 prompt / 立绘 / 门控）
    std::string speaker_display;      // 仅 UI 名牌显示名；空则回退 speaker。不进 prompt。
    std::string portrait_expr;        // 节点强制立绘表情/服装变体（如 school），空则按标签派生
    std::vector<OptionDef> options;
    NodeId default_next, fallback_next;

    RedeemVariant redeem_variant;

    // 支柱一：生命周期
    Seq min_step = 0;
    Seq max_step = 1000000000LL;

    // 物理时间闸门
    std::vector<std::string> phases;         
    int phase_index_min = 0;
    int phase_index_max = 1000000000;

    // 支柱二：准入条件
    Condition requires_fn = &always_true;

    // 排序参数
    int priority = 50;
    double weight = 1.0;
    int affinity_anchor = -1;
    bool once = true;
    int cooldown = 0;
    std::string exclusive_group;

    // 支柱三：可挽回性
    bool redeemable = false;
    Condition redeem_gate = &always_true;
    Seq redeem_expire = 1000000000LL;

    Effects effects;
    IntentHint intent;


    // 👇 1201 重订：链/树结构 + 世界时钟 T0 准入模型
    //  ntype：准入方式，只由链/树入口声明；链内节点继承但不参与判定。
    //  t0：该链/树的基准世界分钟。三类节点的差异 = 相对 t0 的时间关系：
    //      fixed       → world_minutes ∈ [t0, t0+fixed_window]，过期作废
    //      dynamic     → world_minutes >= t0
    //      preposable  → world_minutes < t0
    //      -1 = 不设基准（旧剧本/普通节点，行为退化为固定链且无窗口）
    //  fixed_window：固定链的有效窗口（分钟），-1=仅当刻（<= 同一时刻容差）。
    //  chain_id：所属链/树 id；空串=不属于任何链（普通节点）。
    //  chain_role：入口 "entry" / 链内 "step" / 尾端 "tail"，空串=普通节点。
    //  tail_mark：尾端节点写入的完成标记（如 "seg_school_faint.done"）；
    //             树的不同分支尾端写各自标记，故"走完树"= 走了哪一支。
    //  timeline：作者编排顺序，仅用于 lint 与展示，不再驱动调度。
    //  init_after / insert_at：已废弃（deprecated），仅保留字段兼容旧 JSON 解析；
    //                         所有判定层已改为读 t0 + world_minutes。
    NodeType ntype = NodeType::Fixed;
    int t0 = -1;
    int fixed_window = -1;
    std::string chain_id;
    std::string chain_role;
    std::string tail_mark;
    // time_triggered：该链入口是否由世界时钟主动触发（进 checkTimeTriggers 扫描）。
    // 只有声明 true 的链才会"到点自动弹"；其余链由 C++ 硬编码（旷工/失业）或
    // 选项（夜晚）驱动，避免被时间扫描抢先触发。
    bool time_triggered = false;
    Seq timeline = 0;
    NodeId init_after = "";      // deprecated
    std::vector<NodeId> insert_at;  // deprecated
    TriggerCondition trigger;

    // ---- v5：主线片段门控（2026-11-27，与时间解耦）----
    //  segment：所属片段 id（同一段内多个节点共享，如 "seg_home_arrival"）。空串=普通节点，行为与旧版一致。
    //  location：进入该节点要求玩家当前所在地 id（对应 map_locations.json，如 "home"/"xuanwu_lake"）。
    //            空串=不检查地点。门控只作用于片段起点/段内节点，由 Frontier::gate 判定。
    //  npc：片段入口要求正在对话的 NPC（如 "木子因"）。空串=不检查 NPC。
    //  segment_lock_map：片段进行中是否锁住地图（作者裁定；默认 false，设 true 时 UI 点击地图弹提示）。
    // 注：这些字段全部 additive，缺省不改变任何旧剧本行为；主线推进仍走既有漏斗/白名单，
    //     只是在 Frontier::gate 多一道"地点 + NPC"硬闸， timelines 仅用于 lint，不再驱动顺序。
    std::string segment;
    std::string location;
    std::string npc;
    bool segment_lock_map = false;
    // v6：节点级时间代价（分钟）；-1 = 由编排层按世界时钟规则推导（同场景 / 换幕）。
    int time_cost = -1;

    // ---- v7：日常链 routine（2026-12-02）----
    // routine：该节点属于「日常链」（公司/家等可复用地点链）。日常链不进 Frontier 候选池，
    //          由地点入口显式仲裁启动；每天复用，完成标记写 routine_done:<id>@D{n}，
    //          与剧情链的 chain_done 完全隔离，不参与 require_chains 依赖判定。
    // routine_id：日常链归属（"company" / "home"）。
    // slice_from / slice_to：切片在当日钟点上的窗口（分钟 0..1439）；进入地点时按当前
    //                       clock 选落在窗口内的切片起演。-1/-1 = 非切片节点（入口/尾）。
    // advance_to_clock：演完该节点后把世界时钟推进到当日这个钟点（分钟）；目标 <= 当前
    //                   钟点按次日处理。用于「18:00 下班」「次日 06:00 醒来」的整段跳跃。
    // preemptable：该 routine 节点允许在切片边界被剧情链抢占（默认 true）。
    // preempt_story：剧情链入口声明「允许抢占日常链」；缺省 false，避免旷工/公司链被误抢。
    bool routine = false;
    std::string routine_id;
    int slice_from = -1;
    int slice_to = -1;
    int advance_to_clock = -1;
    // advance_to_clock_nextday：目标钟点 <= 当前时是否按次日处理。
    //   true  = 次日（如 23:00 晚安 → 06:00 醒来）
    //   false = 当日（如 18:00 下班；若已过 18:00 则不回拨，就地演完）
    bool advance_to_clock_nextday = false;
    bool preemptable = true;
    bool preempt_story = false;
    // routine_role：日常链内部角色 "entry" / "slice" / "tail"；空串=不是日常链节点。
    // 独立于 chain_role，故 routine 链不进 Catalog 的 chain 索引，也不受剧情链 lint 约束。
    std::string routine_role;

    // ---- v5.1：NPC 内联支线（2026-11-27）----
    //  auto_match：是否参与文本过滤漏斗的自动匹配。默认 true（旧行为）。
    //              由 world_npcs.json 合并进来的支线节点一律 false：只能被显式 reroute 进入，
    //              防止玩家在自由探索时随口一句被 L2 匹配进"少女求拍照"这类支线。
    //  on_exit：演完后的去向标记。当前只有 "explore"：回到抵达页（自由探索态）。
    //           空串=按普通节点的 next/default_next 继续。
    bool auto_match = true;
    std::string on_exit;

    // ---- 判定 helper ------------------------------------------------------
    int bucket() const noexcept { return bucket_of(kind); }

    bool window_ok(Seq seq) const noexcept {
        return seq >= min_step && seq <= max_step;
    }
    bool phase_ok(const std::string& phase, int phase_index) const {
        if (!phases.empty()) {
            bool found = false;
            for (const auto& p : phases) if (p == phase) { found = true; break; }
            if (!found) return false;
        }
        return phase_index >= phase_index_min && phase_index <= phase_index_max;
    }
};

// v4：评估一个 TriggerCondition 是否满足（armed/anchor 之后的二次闸门）。
// 空 condition（全默认值）视为恒真。与 Condition DSL（requires_fn）正交：
// trigger 不进入 candidate_ids 的 tag/item 依赖倒排，由 Frontier 在 gate 阶段单独求值。
inline bool trigger_satisfied(const TriggerCondition& tc, const GameState& st) {
    for (const auto& t : tc.tags_all) if (!st.has_tag(t)) return false;
    if (!tc.tags_any.empty()) {
        bool any = false;
        for (const auto& t : tc.tags_any) if (st.has_tag(t)) { any = true; break; }
        if (!any) return false;
    }
    if (st.seq < tc.min_step) return false;
    if (!tc.require_node.empty() && st.visited.count(tc.require_node) == 0) return false;
    if (!tc.required_phase.empty() && st.phase != tc.required_phase) return false;
    if (tc.violation_count > 0 && st.violation_count < tc.violation_count) return false;
    if (tc.min_world_minutes >= 0 && st.world_minutes < tc.min_world_minutes) return false;
    if (tc.max_world_minutes >= 0 && st.world_minutes > tc.max_world_minutes) return false;
    // 1201：链完成标记（写入 st.tags，命名空间 chain_done:<mark>）
    for (const auto& c : tc.require_chains)
        if (!st.has_tag("chain_done:" + c)) return false;
    if (!tc.require_chains_any.empty()) {
        bool any = false;
        for (const auto& c : tc.require_chains_any)
            if (st.has_tag("chain_done:" + c)) { any = true; break; }
        if (!any) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
//  Catalog：剧本字典 + 倒排索引
// ---------------------------------------------------------------------------
class Catalog {
public:
    std::unordered_map<NodeId, NodeSpec> nodes;
    std::vector<std::string> phases;   

    // v5.1：地图解锁锚点 timeline。story 顶层 map_unlock_after 指向的节点 timeline；
    // 0 = 不设开局锁。当前节点 timeline 小于该值时，地图按钮锁定。
    Seq map_unlock_seq = 0;

    void put(NodeSpec n) { nodes[n.id] = std::move(n); }

    const NodeSpec* find(const NodeId& id) const {
        auto it = nodes.find(id);
        return it == nodes.end() ? nullptr : &it->second;
    }

    // 1201：有效时间线位置改用 t0（世界分钟）派生，不再是节点锚点。
    // 仍返回 Seq 以兼容既有 lint / UI 展示；值为 t0（若设置），否则回退 timeline。
    Seq effectiveTimeline(const NodeId& id) const {
        const NodeSpec* n = find(id);
        if (!n) return 0;
        if (n->t0 >= 0) return static_cast<Seq>(n->t0);
        return n->timeline;
    }

    // 1201：链/树索引。入口唯一，尾端可多个（树的不同分支）。
    std::unordered_map<std::string, NodeId> entry_by_chain;
    std::unordered_map<std::string, std::vector<NodeId>> tails_by_chain;
    std::unordered_set<std::string> chain_ids;

    void finalize_chains() {
        entry_by_chain.clear();
        tails_by_chain.clear();
        chain_ids.clear();
        for (const auto& kv : nodes) {
            const NodeSpec& n = kv.second;
            if (n.chain_id.empty()) continue;
            chain_ids.insert(n.chain_id);
            if (n.chain_role == "entry" || n.chain_role == "single")
                entry_by_chain[n.chain_id] = n.id;
            if (n.chain_role == "tail" || n.chain_role == "single")
                tails_by_chain[n.chain_id].push_back(n.id);
        }
        for (auto& kv : tails_by_chain)
            std::sort(kv.second.begin(), kv.second.end());
    }

    int phase_index_of(const std::string& p) const {
        for (std::size_t i = 0; i < phases.size(); ++i) if (phases[i] == p) return static_cast<int>(i);
        return -1;
    }

    struct Index {
        std::unordered_map<TagId, std::unordered_set<NodeId>> by_tag;
        std::unordered_map<ItemId, std::unordered_set<NodeId>> by_item;
        std::unordered_set<NodeId> always;
        std::unordered_map<NodeId, std::unordered_set<NodeId>> neighbors;  
    };
    Index index;

    std::unordered_map<NodeId, std::vector<TagId>>  depends_tags;
    std::unordered_map<NodeId, std::vector<ItemId>> depends_items;

    void finalize_index() {
        index = Index();
        for (const auto& kv : nodes) {
            const NodeId& id = kv.first;
            const NodeSpec& n = kv.second;
            std::unordered_set<NodeId> out;
            for (const auto& o : n.options) if (!o.next.empty()) out.insert(o.next);
            if (!n.default_next.empty())  out.insert(n.default_next);
            if (!n.fallback_next.empty()) out.insert(n.fallback_next);
            index.neighbors[id] = std::move(out);

            // v5.1：支线节点只走显式 reroute，不登记进自动匹配索引
            // （neighbors 已写入，供合法性校验；always/by_tag/by_item 一律不留）
            if (!n.auto_match) continue;

            auto dt = depends_tags.find(id);
            auto di = depends_items.find(id);
            bool has_dep = (dt != depends_tags.end() && !dt->second.empty())
                        || (di != depends_items.end() && !di->second.empty());
            if (!has_dep) {
                index.always.insert(id);
            } else {
                if (dt != depends_tags.end())
                    for (const auto& t : dt->second) index.by_tag[t].insert(id);
                if (di != depends_items.end())
                    for (const auto& i : di->second) index.by_item[i].insert(id);
            }
        }
    }

    // 👈 收敛候选集（修复"剧情乱"）：不再把 index.always（所有无 requires 依赖的节点）
    //    在每一步全局召回。候选仅限：当前节点的出边(neighbors) + 已满足的 tag/item 依赖节点。
    //    动态/可前置节点由 Frontier::gate 统一裁决（v4），不走此处全局平铺。
    std::vector<NodeId> candidate_ids(const std::unordered_set<TagId>& tags,
                                      const std::unordered_set<ItemId>& items,
                                      const NodeId& current) const {
        std::unordered_set<NodeId> acc;
        auto nb = index.neighbors.find(current);
        if (nb != index.neighbors.end()) acc.insert(nb->second.begin(), nb->second.end());
        for (const auto& t : tags)  { auto it = index.by_tag.find(t);  if (it != index.by_tag.end())  acc.insert(it->second.begin(), it->second.end()); }
        for (const auto& i : items) { auto it = index.by_item.find(i); if (it != index.by_item.end()) acc.insert(it->second.begin(), it->second.end()); }
        return std::vector<NodeId>(acc.begin(), acc.end());
    }
};

}  // namespace nx