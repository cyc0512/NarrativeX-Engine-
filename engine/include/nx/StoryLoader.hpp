// ---------------------------------------------------------------------------
//  NarrativeX Engine :: nx/StoryLoader.hpp
//  把 data/story_v2.json 编译成 Catalog 与 GameState。
// ---------------------------------------------------------------------------
#pragma once

#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>

#include "Frontier.hpp"
#include "GameState.hpp"
#include "IntentMatch.hpp"
#include "NodeModel.hpp"
#include "PromptAssembler.hpp"
#include "Types.hpp"

#include "json.hpp"          // 项目已 vendored 于 include/json.hpp (v3.10.1)

namespace nx {

class StoryLoader {
public:
    using Json = nlohmann::json;

    // 编译剧本。发现任何结构性错误立即抛 NxError::BadScript（fail-fast）。
    static Catalog load(const std::string& json_text) {
        Json doc = Json::parse(json_text);
        Catalog cat;

        if (doc.contains("phases") && doc["phases"].is_array())
            for (const auto& p : doc["phases"]) cat.phases.push_back(p.get<std::string>());

        const NodeId entry = doc.contains("entry") ? doc["entry"].get<std::string>() : "0";

        if (!doc.contains("nodes") || !doc["nodes"].is_object())
            throw NxError(NxError::Code::BadScript, "剧本缺少 nodes 对象");

        for (auto it = doc["nodes"].begin(); it != doc["nodes"].end(); ++it) {
            const NodeId id = it.key();
            cat.put(compile_node(id, it.value(), cat));
        }

        cat.finalize_index();
        cat.finalize_chains();

        // v5.1：地图解锁锚点。story 顶层 map_unlock_after 指向的节点，其 timeline 即解锁阈值；
        // 当前节点 timeline 小于该值 → 地图锁定（开局主线阶段用）。缺省不设锁。
        if (doc.contains("map_unlock_after") && doc["map_unlock_after"].is_string()) {
            const NodeId anchor = doc["map_unlock_after"].get<std::string>();
            const NodeSpec* a = cat.find(anchor);
            if (a) cat.map_unlock_seq = a->timeline;
        }

        validate(cat, entry);
        return cat;
    }

    static GameState new_state(const std::string& session_id, int initial_affinity = 90,
                               const NodeId& entry = "0", std::uint64_t seed = 0xC0FFEEull) {
        GameState st;
        st.session_id = session_id;
        st.current_node = entry;
        st.affinity = initial_affinity;
        st.rng_state = seed;
        return st;
    }

    // 从快照 JSON 恢复
    static GameState state_from_json(const std::string& text) {
        Json d = Json::parse(text);
        GameState st;
        st.session_id = d.value("session_id", "local");
        st.seq = d.value("seq", 0LL);
        st.phase = d.value("phase", "evening");
        st.phase_index = d.value("phase_index", 0);
        st.current_node = d.value("current_node", "0");
        st.affinity = d.value("affinity", 90);
        st.violation_count = d.value("violation_count", 0);
        st.location = d.value("location", "home");   // v5：旧档缺省 home，向后兼容
        st.world_minutes = d.value("world_minutes", 0);   // v6：旧档缺省 0 = 起点时刻
        // v7：逐 NPC 关系。旧档没有 relationships 时，把全局 affinity 迁到木子因名下，
        // 保证"哥哥"这条主关系的历史投入不被丢弃；其余 NPC 仍走 baseline 缺省。
        if (d.contains("relationships") && d["relationships"].is_object()) {
            for (auto it = d["relationships"].begin(); it != d["relationships"].end(); ++it) {
                const auto& v = it.value();
                NpcRelationship r;
                r.affinity      = v.value("affinity", 50);
                r.trust         = v.value("trust", 50);
                r.stage         = v.value("stage", std::string("stranger"));
                r.progress_node = v.value("progress_node", std::string());
                r.tone          = v.value("tone", std::string());
                r.affinity_low  = v.value("affinity_low", false);
                r.trust_low     = v.value("trust_low", false);
                r.violation_count = v.value("violation_count", 0);
                st.relationships[it.key()] = r;
            }
        } else {
            NpcRelationship r;
            r.affinity = st.affinity;   // 旧档全局好感 → 木子因
            r.trust    = 90;            // 多年收养，信赖起点高
            r.stage    = "family";
            r.affinity_low = (r.affinity < 50);
            r.trust_low    = false;
            st.relationships["muziyin"] = r;
        }
        if (d.contains("emotions")) {                      // v6：瞬时情绪滚动槽
            for (const auto& e : d["emotions"])
                st.emotions.push_back({e.value("tag", ""), e.value("at", 0LL)});
        }
        if (d.contains("tags"))  for (const auto& t : d["tags"])  st.tags.insert(t.get<std::string>());
        if (d.contains("items")) for (const auto& i : d["items"]) st.items.insert(i.get<std::string>());
        if (d.contains("visited"))
            for (auto it = d["visited"].begin(); it != d["visited"].end(); ++it)
                st.visited[it.key()] = it.value().get<Seq>();
        if (d.contains("last_visit"))
            for (auto it = d["last_visit"].begin(); it != d["last_visit"].end(); ++it)
                st.last_visit[it.key()] = it.value().get<Seq>();
        if (d.contains("visit_count"))
            for (auto it = d["visit_count"].begin(); it != d["visit_count"].end(); ++it)
                st.visit_count[it.key()] = it.value().get<int>();
        if (d.contains("pending")) {
            for (const auto& p : d["pending"]) {
                PendingEntry e;
                e.node_id = p.value("node_id", "");
                e.birth_seq = p.value("birth_seq", 0LL);
                e.reason = p.value("reason", "unselected");
                e.source_node = p.value("source_node", "");
                e.attempts = p.value("attempts", 0);
                e.awake = p.value("awake", false);
                e.awake_seq = p.value("awake_seq", -1LL);
                st.pending.push_back(e);
            }
        }
        st.rng_state = d.value("rng_state", 0xC0FFEEull);
        st.summary = d.value("summary", "");
        if (d.contains("history_tail"))
            for (const auto& h : d["history_tail"])
                st.history_tail.push_back({h.value("role", ""), h.value("content", "")});
        return st;
    }

    static std::string state_to_json(const GameState& st) {
        Json d;
        d["session_id"] = st.session_id;
        d["seq"] = st.seq;
        d["phase"] = st.phase;
        d["phase_index"] = st.phase_index;
        d["current_node"] = st.current_node;
        d["affinity"] = st.affinity;
        d["violation_count"] = st.violation_count;
        d["location"] = st.location;   // v5：主线解耦后的当前所在地
        d["world_minutes"] = st.world_minutes;   // v6：世界时钟累计分钟（背景层）
        d["relationships"] = Json::object();     // v7：逐 NPC 关系（只含被触碰/长期者）
        for (const auto& kv : st.relationships) {
            const auto& r = kv.second;
            Json o;
            o["affinity"]      = r.affinity;
            o["trust"]         = r.trust;
            o["stage"]         = r.stage;
            o["progress_node"] = r.progress_node;
            o["tone"]          = r.tone;
            o["affinity_low"]  = r.affinity_low;
            o["trust_low"]     = r.trust_low;
            o["violation_count"] = r.violation_count;
            d["relationships"][kv.first] = o;
        }
        d["emotions"] = Json::array();           // v6：瞬时情绪（只给语气，不进门控）
        for (const auto& e : st.emotions) {
            Json o;
            o["tag"] = e.tag;
            o["at"]  = e.at;
            d["emotions"].push_back(o);
        }
        d["tags"] = Json::array();
        for (const auto& t : st.tags) d["tags"].push_back(t);
        d["items"] = Json::array();
        for (const auto& i : st.items) d["items"].push_back(i);
        d["visited"] = Json::object();
        for (const auto& kv : st.visited) d["visited"][kv.first] = kv.second;
        d["last_visit"] = Json::object();
        for (const auto& kv : st.last_visit) d["last_visit"][kv.first] = kv.second;
        d["visit_count"] = Json::object();
        for (const auto& kv : st.visit_count) d["visit_count"][kv.first] = kv.second;
        d["pending"] = Json::array();
        for (const auto& p : st.pending) {
            Json e;
            e["node_id"] = p.node_id; e["birth_seq"] = p.birth_seq; e["reason"] = p.reason;
            e["source_node"] = p.source_node; e["attempts"] = p.attempts;
            e["awake"] = p.awake; e["awake_seq"] = p.awake_seq;
            d["pending"].push_back(e);
        }
        d["rng_state"] = st.rng_state;
        d["summary"] = st.summary;
        d["history_tail"] = Json::array();
        for (const auto& h : st.history_tail) {
            Json t; t["role"] = h.role; t["content"] = h.content;
            d["history_tail"].push_back(t);
        }
        return d.dump();
    }

    // ---- 从剧本 JSON 读取可调参数 ----
    static FrontierWeights frontier_weights(const Json& doc) {
        FrontierWeights w;
        const Json& c = doc.contains("frontier") ? doc["frontier"] : doc;
        w.base = c.value("w_base", w.base);
        w.urgency = c.value("w_urgency", w.urgency);
        w.staleness = c.value("w_staleness", w.staleness);
        w.affinity = c.value("w_affinity", w.affinity);
        w.recency = c.value("w_recency", w.recency);
        w.cooldown = c.value("w_cooldown", w.cooldown);
        w.pending_age = c.value("w_pending_age", w.pending_age);
        w.staleness_tau = c.value("staleness_tau", w.staleness_tau);
        w.urgency_horizon = c.value("urgency_horizon", w.urgency_horizon);
        w.top_k = c.value("top_k", w.top_k);
        w.temperature = c.value("temperature", w.temperature);
        return w;
    }

    static IntentWeights intent_weights(const Json& doc) {
        IntentWeights w;
        const Json& c = doc.contains("intent") ? doc["intent"] : doc;
        w.kw_hit = c.value("kw_hit_score", w.kw_hit);
        w.kw_full_bonus = c.value("kw_full_bonus", w.kw_full_bonus);
        w.sim = c.value("sim_weight", w.sim);
        w.neg_penalty = c.value("neg_penalty", w.neg_penalty);
        w.l0_confident = c.value("l0_confident", w.l0_confident);
        w.l1_margin = c.value("l1_margin", w.l1_margin);
        w.mmr_lambda = c.value("mmr_lambda", w.mmr_lambda);
        w.top_k = c.value("top_k", w.top_k);
        return w;
    }

    static PromptBudget prompt_budget(const Json& doc) {
        PromptBudget b;
        const Json& c = doc.contains("budget") ? doc["budget"] : doc;
        b.persona = c.value("persona", b.persona);
        b.world = c.value("world", b.world);
        b.summary = c.value("summary", b.summary);
        b.history = c.value("history", b.history);
        b.routes = c.value("routes", b.routes);
        b.output = c.value("output", b.output);
        b.max_history_turns = c.value("max_history_turns", b.max_history_turns);
        b.total_tokens = c.value("total_tokens", b.total_tokens);
        return b;
    }

    // ---- 剧本诊断 ----
    static std::vector<std::string> lint(const Catalog& cat, const NodeId& entry) {
        std::vector<std::string> errs;
        bool has_fallback = false;
        for (const auto& kv : cat.nodes) {
            const NodeSpec& n = kv.second;
            if (n.kind == NodeKind::Fallback) has_fallback = true;
            auto bad = [&](const std::string& field, const NodeId& tgt) {
                if (!tgt.empty() && cat.find(tgt) == nullptr)
                    errs.push_back("节点 " + n.id + " 的 " + field + "='" + tgt + "' 不存在");
            };
            bad("default_next", n.default_next);
            bad("fallback_next", n.fallback_next);
            for (const auto& o : n.options) bad("options.next", o.next);
            if (n.redeemable && n.redeem_expire <= 0)
                errs.push_back("节点 " + n.id + " redeemable=true 但 redeem_expire<=0，永不可能挽回");
            if (n.redeemable && !n.redeem_variant.has)
                errs.push_back("节点 " + n.id + " redeemable=true 但缺少 presentation.redeem_variant");
            if (n.intent.description.empty() && n.kind != NodeKind::Fallback)
                errs.push_back("节点 " + n.id + " 缺少 intent.description，AI 将无法判断这条路通向什么");

            // ---- 1201 结构不变量：世界时钟 T0 + 链/树结构 ----
            if (n.chain_role == "entry") {
                if (n.t0 < 0)
                    errs.push_back("链入口 " + n.id + " 缺少 t0（世界分钟基准）");
                if (n.chain_id.empty())
                    errs.push_back("链入口 " + n.id + " 缺少 chain_id");
                if (n.ntype == NodeType::Fixed && n.fixed_window < -1)
                    errs.push_back("固定链入口 " + n.id + " 的 fixed_window 非法");
            }
            if ((n.chain_role == "tail" || n.chain_role == "single") && n.tail_mark.empty())
                errs.push_back("链尾 " + n.id + " 缺少 tail_mark（完成标记）");
            if (!n.tail_mark.empty() && n.chain_role != "tail" && n.chain_role != "single")
                errs.push_back("节点 " + n.id + " 声明 tail_mark 但 chain_role 不是 tail/single");
            if (n.chain_role == "single" && !n.options.empty())
                errs.push_back("单节点链 " + n.id + " 不应有 options（single 表示入口即尾端）");
            if (!n.chain_id.empty() && n.chain_role.empty())
                errs.push_back("节点 " + n.id + " 声明 chain_id 但缺少 chain_role(entry/step/tail/single)");
            // 禁止回退：任何节点（含固定骨架）都不得指向时间线更早的非结局节点。
            // 固定骨架是静态链 / 二叉链（不动）；动态 / 可前置节点挂在其分支上可自由向前分叉，
            // 但整图（骨架 + 挂载）一律不得倒流回更早时间线——这是"剧情不紊乱"的硬保证。
            {
                auto back = [&](const std::string& field, const NodeId& tgt) {
                    if (tgt.empty() || tgt == "-1") return;
                    const NodeSpec* t = cat.find(tgt);
                    if (t == nullptr || t->terminal) return;
                    if (n.timeline > 0 && t->timeline > 0 && t->timeline < n.timeline)
                        errs.push_back("节点 " + n.id + " (" + node_type_name(n.ntype)
                            + ") 的 " + field + "='" + tgt + "' 指向更早时间线 tl"
                            + std::to_string(t->timeline) + " < tl"
                            + std::to_string(n.timeline) + "，违反禁止回退");
                };
                back("default_next", n.default_next);
                for (const auto& o : n.options) back("options.next", o.next);
            }
        }
        // 1201：每条链/树必须有且仅有一个入口，且至少有一个尾端。
        for (const auto& cid : cat.chain_ids) {
            auto e = cat.entry_by_chain.find(cid);
            if (e == cat.entry_by_chain.end())
                errs.push_back("链 " + cid + " 缺少 entry 节点");
            auto t = cat.tails_by_chain.find(cid);
            if (t == cat.tails_by_chain.end() || t->second.empty())
                errs.push_back("链 " + cid + " 缺少 tail 节点（无法写完成标记）");
        }

        if (!has_fallback)
            errs.push_back("剧本缺少 kind=fallback 的兜底节点：一旦 Frontier 重算为空就会死锁");
        if (cat.find(entry) == nullptr)
            errs.push_back("入口节点 '" + entry + "' 不存在");
        return errs;
    }

    static void validate(const Catalog& cat, const NodeId& entry) {
        auto errs = lint(cat, entry);
        if (!errs.empty()) {
            std::string msg = "剧本校验失败:\n";
            for (const auto& e : errs) msg += "  - " + e + "\n";
            throw NxError(NxError::Code::BadScript, msg);
        }
    }

private:
    struct Deps {
        std::vector<TagId> tags;
        std::vector<ItemId> items;
        long long affinity_sum = 0;
        int affinity_n = 0;
    };

    static std::string opt_str(const Json& obj, const char* key, const std::string& def = "") {
        if (!obj.is_object() || !obj.contains(key)) return def;
        const Json& v = obj[key];
        if (v.is_null()) return def;
        if (!v.is_string())
            throw NxError(NxError::Code::BadScript, std::string("字段 '") + key + "' 应为字符串，实际为 " + v.type_name());
        return v.get<std::string>();
    }
    
    static std::vector<std::string> opt_strs(const Json& obj, const char* key) {
        std::vector<std::string> v;
        if (!obj.is_object() || !obj.contains(key)) return v;
        const Json& a = obj[key];
        if (!a.is_array()) return v;
        for (const auto& x : a)
            if (x.is_string()) v.push_back(x.get<std::string>());
        return v;
    }

    static NodeSpec compile_node(const NodeId& id, const Json& raw, Catalog& cat) {
        NodeSpec n;
        n.id = id;
        n.kind = parse_kind(opt_str(raw, "kind", "scripted"));
        n.ntype = parse_type(opt_str(raw, "type", "fixed"));   // v4：缺省 Fixed，兼容 v3
        n.terminal = raw.value("terminal", false) || id == "-1";

        if (raw.contains("presentation") && raw["presentation"].is_object()) {
            const Json& p = raw["presentation"];
            n.narrator  = opt_str(p, "narrator");
            n.npc_text  = opt_str(p, "npc_text");
            n.npc_state = opt_str(p, "npc_state");
            n.hint      = opt_str(p, "hint");
            n.speaker   = opt_str(p, "speaker", "木子因");
            n.speaker_display = opt_str(p, "display_speaker", "");
            n.portrait_expr = opt_str(p, "portrait_expr", "");
            if (p.contains("redeem_variant") && p["redeem_variant"].is_object()) {
                const Json& rv = p["redeem_variant"];
                n.redeem_variant.narrator  = opt_str(rv, "narrator");
                n.redeem_variant.npc_text  = opt_str(rv, "npc_text");
                n.redeem_variant.npc_state = opt_str(rv, "npc_state");
                n.redeem_variant.has = !n.redeem_variant.narrator.empty()
                                    || !n.redeem_variant.npc_text.empty()
                                    || !n.redeem_variant.npc_state.empty();
            }
        }
        if (raw.contains("options") && raw["options"].is_array())
            for (const auto& o : raw["options"]) {
                OptionDef d;
                d.text = opt_str(o, "text");
                d.next = opt_str(o, "next");
                d.advance_minutes = o.value("advance_minutes", -1);
                n.options.push_back(d);
            }
        n.default_next  = opt_str(raw, "default_next");
        n.fallback_next = opt_str(raw, "fallback_next");

        if (raw.contains("window")) {
            const Json& w = raw["window"];
            n.min_step = w.value("min_step", 0LL);
            n.max_step = w.value("max_step", 1000000000LL);
        }
        if (raw.contains("phase") && raw["phase"].is_object()) {
            const Json& p = raw["phase"];
            n.phases = opt_strs(p, "allow");
            n.phase_index_min = p.value("min_index", 0);
            n.phase_index_max = p.value("max_index", 1000000000);
        }

        Deps deps;
        n.requires_fn = raw.contains("requires") ? compile_cond(raw["requires"], deps) : Condition(&always_true);
        cat.depends_tags[id] = deps.tags;
        cat.depends_items[id] = deps.items;
        n.affinity_anchor = deps.affinity_n > 0 ? static_cast<int>(deps.affinity_sum / deps.affinity_n) : -1;

        n.priority = raw.value("priority", 50);
        n.weight = raw.value("weight", 1.0);
        n.once = raw.value("once", true);
        n.cooldown = raw.value("cooldown", 0);
        n.exclusive_group = opt_str(raw, "exclusive_group");

        n.redeemable = raw.value("redeemable", false);
        n.redeem_expire = raw.value("redeem_expire", 1000000000LL);
        if (raw.contains("redeem_gate")) {
            Deps gdeps;
            n.redeem_gate = compile_cond(raw["redeem_gate"], gdeps);
        } else {
            n.redeem_gate = n.requires_fn;
        }

        if (raw.contains("effects") && raw["effects"].is_object()) {
            const Json& e = raw["effects"];
            n.effects.add_tags = opt_strs(e, "add_tags");
            n.effects.remove_tags = opt_strs(e, "remove_tags");
            n.effects.add_items = opt_strs(e, "add_items");
            n.effects.remove_items = opt_strs(e, "remove_items");
            n.effects.affinity_delta = e.value("affinity_delta", 0.0);
            n.effects.set_phase = opt_str(e, "set_phase");
            n.effects.violation_delta = e.value("violation_delta", 0);
            n.effects.summary_hint = opt_str(e, "summary_hint");
        }

        if (raw.contains("intent") && raw["intent"].is_object()) {
            const Json& it = raw["intent"];
            n.intent.description = it.contains("description") ? opt_str(it, "description") : n.hint;
            n.intent.keywords = opt_strs(it, "keywords");
            n.intent.examples = opt_strs(it, "examples");
            n.intent.negatives = opt_strs(it, "negatives");
            n.intent.must_freeform = it.value("must_freeform", false);
        }


        // 👇 1201：世界时钟 T0 + 链/树结构（additive，旧脚本缺省即普通节点）
        n.timeline = raw.value("timeline", 0LL);
        n.t0 = raw.value("t0", -1);
        n.fixed_window = raw.value("fixed_window", -1);
        n.chain_id = opt_str(raw, "chain_id");
        n.chain_role = opt_str(raw, "chain_role");
        n.tail_mark = opt_str(raw, "tail_mark");
        n.time_triggered = raw.value("time_triggered", false);
        n.init_after = opt_str(raw, "init_after");   // deprecated
        n.insert_at = opt_strs(raw, "insert_at");    // deprecated
        // trigger 是"武装/命中锚点之后"的二次闸门，刻意不入 depends_tags/depends_items，
        // 因此不会污染 candidate_ids 的 tag·item 倒排；它只由 Frontier::gate 单独求值。
        n.trigger = parse_trigger(raw, "trigger");

        // v5：主线片段门控字段（additive，缺省空串/false，不影响旧剧本）
        n.segment = opt_str(raw, "segment");
        n.location = opt_str(raw, "location");
        n.npc = opt_str(raw, "npc");
        n.segment_lock_map = raw.value("segment_lock_map", false);
        // v6：节点级时间代价（分钟）。-1 = 按 world_clock.json 规则推导（同场景 5 / 换幕 30）；
        //     作者可写 time_cost: 480 表示「这一节点过去了半天」（如 睡去→次日清晨）。
        n.time_cost = raw.value("time_cost", -1);

        // v7：日常链字段（additive，缺省 false/-1，旧剧本零影响）
        n.routine = raw.value("routine", false);
        n.routine_id = opt_str(raw, "routine_id");
        n.slice_from = raw.value("slice_from", -1);
        n.slice_to = raw.value("slice_to", -1);
        n.advance_to_clock = raw.value("advance_to_clock", -1);
        n.advance_to_clock_nextday = raw.value("advance_to_clock_nextday", false);
        n.preemptable = raw.value("preemptable", true);
        n.preempt_story = raw.value("preempt_story", false);
        n.routine_role = opt_str(raw, "routine_role");

        // v5.1：NPC 内联支线字段（additive，缺省 auto=true/on_exit=""，不影响旧剧本）
        n.auto_match = raw.value("auto", true);
        n.on_exit    = opt_str(raw, "on_exit");

        return n;
    }

    static NodeKind parse_kind(const std::string& s) {
        if (s == "scripted")   return NodeKind::Scripted;
        if (s == "scene")      return NodeKind::Scene;
        if (s == "emergent")   return NodeKind::Emergent;
        if (s == "redemption") return NodeKind::Redemption;
        if (s == "ending")     return NodeKind::Ending;
        if (s == "fallback")   return NodeKind::Fallback;
        throw NxError(NxError::Code::BadScript, "未知 kind: " + s);
    }

    // v4：解析节点 type 字段（缺省 fixed，向后兼容 v3）。
    static NodeType parse_type(const std::string& s) {
        if (s == "fixed")      return NodeType::Fixed;
        if (s == "dynamic")    return NodeType::Dynamic;
        if (s == "preposable") return NodeType::Preposable;
        throw NxError(NxError::Code::BadScript, "未知 type: " + s);
    }

    // v4：解析 trigger 对象（武装/锚点后的二次闸门）。
    // v4 二次闸门，独立于其它条件，但**不**写入 deps（避免污染候选倒排）。
    static TriggerCondition parse_trigger(const Json& raw, const char* key) {
        TriggerCondition tc;
        if (!raw.contains(key) || !raw[key].is_object()) return tc;
        const Json& t = raw[key];
        tc.tags_all = opt_strs(t, "tags_all");
        tc.tags_any = opt_strs(t, "tags_any");
        tc.min_step = t.value("min_step", 0);
        tc.require_node = opt_str(t, "require_node");
        tc.required_phase = opt_str(t, "required_phase");
        tc.violation_count = t.value("violation_count", 0);
        tc.min_world_minutes = t.value("min_world_minutes", -1);
        tc.max_world_minutes = t.value("max_world_minutes", -1);
        tc.require_chains = opt_strs(t, "require_chains");
        tc.require_chains_any = opt_strs(t, "require_chains_any");
        return tc;
    }

    static Condition compile_cond(const Json& c, Deps& deps) {
        if (!c.is_object()) throw NxError(NxError::Code::BadScript, "条件必须是 JSON 对象");
        if (c.empty()) return Condition(&always_true);
        if (c.size() != 1) throw NxError(NxError::Code::BadScript, "每个条件对象只能有一个算子");

        const std::string op = c.begin().key();
        const Json& arg = c.begin().value();

        if (op == "true")  return Condition(&always_true);
        if (op == "false") return Condition(&always_false);

        if (op == "all" || op == "any") {
            std::vector<Condition> cs;
            if (!arg.is_array()) throw NxError(NxError::Code::BadScript, op + " 需要数组");
            for (const auto& sub : arg) cs.push_back(compile_cond(sub, deps));
            return op == "all" ? all_of(std::move(cs)) : any_of(std::move(cs));
        }
        if (op == "not") return not_of(compile_cond(arg, deps));

        auto list = [&]() {
            std::vector<std::string> v;
            if (!arg.is_array()) throw NxError(NxError::Code::BadScript, op + " 需要数组");
            for (const auto& x : arg) v.push_back(x.get<std::string>());
            return v;
        };
        auto num = [&]() {
            if (!arg.is_number()) throw NxError(NxError::Code::BadScript, op + " 需要数字");
            return arg.get<long long>();
        };

        if (op == "tag")       { auto s = arg.get<std::string>(); deps.tags.push_back(s); return has_tag(s); }
        if (op == "tags_all")  { auto v = list(); deps.tags.insert(deps.tags.end(), v.begin(), v.end()); return has_all_tags(v); }
        if (op == "tags_any")  { auto v = list(); deps.tags.insert(deps.tags.end(), v.begin(), v.end()); return has_any_tag(v); }
        if (op == "tag_none")  return has_no_tag(list());
        if (op == "item")      { auto s = arg.get<std::string>(); deps.items.push_back(s); return has_item(s); }
        if (op == "items_all") { auto v = list(); deps.items.insert(deps.items.end(), v.begin(), v.end()); return has_all_items(v); }

        if (op == "affinity_gte") { long long v = num(); deps.affinity_sum += v; ++deps.affinity_n; return affinity_at_least(static_cast<int>(v)); }
        if (op == "affinity_lte") { long long v = num(); deps.affinity_sum += v; ++deps.affinity_n; return affinity_at_most(static_cast<int>(v)); }

        if (op == "visited")    return visited(arg.get<std::string>());
        if (op == "not_visited") return not_visited(arg.get<std::string>());
        if (op == "visit_count_gte") {
            if (!arg.is_array() || arg.size() != 2)
                throw NxError(NxError::Code::BadScript, "visit_count_gte 需要 [nodeId, n]");
            return visit_count_at_least(arg[0].get<std::string>(), arg[1].get<int>());
        }
        if (op == "step_gte") return step_at_least(static_cast<Seq>(num()));
        if (op == "step_lte") return step_at_most(static_cast<Seq>(num()));
        if (op == "phase_in") return phase_in(list());
        if (op == "phase_index_gte") return phase_index_at_least(static_cast<int>(num()));

        throw NxError(NxError::Code::BadScript, "未知条件算子: " + op);
    }
};

}  // namespace nx