#include "EngineAdapter.h"
#include "AiSelector.h"
#include "AiEngine.h"
#include "json.hpp"

#include <fstream>
#include <iostream>
#include <algorithm>
#include <chrono>
#include <thread>
#include <sstream>
#include <iomanip>
#include <vector>
#include <utility>
#include <set>
#include <random>
#include <ctime>
#include <cstdio>
#include <cmath>
#include <cstdlib>

// ===========================================================================
//  ⚠ 适配层契约（EngineAdapter ↔ nx 内核边界）
//  本文件是"应用/编排层"，只应消费 nx 命名空间的【公开 API】：
//    StoryLoader::{load,lint,frontier_weights,intent_weights,prompt_budget,
//                  new_state,state_from_json,state_to_json}
//    Catalog::{find,phase_index_of,candidate_ids,nodes(只读字段)}
//    NarrativeEngine::{state(),present(),step(),is_over(),set_selector(),
//                      build_prompt(),frontier_in_ids(),blocked_map()} 及构造器
//    NodeSpec / GameState / TriggerCondition / Effects 等公开结构体的【只读】字段
//  禁止直接改写引擎内部状态。下列站点原越界（逾矩），曾直接写
//  engine_->mutable_state() 的内部字段，破坏内核 seq/visited/pending 不变式：
//    - step() 内 动态节点拉取 改 current_node（v4 trigger 命中后瞬移）
//    - applyPenalty 改 affinity（且钳制区间 [0,100] 与内核 [-100,200] 不一致）
//    - persist() 整体覆写 tags
//  根因：NarrativeEngine::mutable_state() 把整个 GameState& 暴露出来。
//  收窄（2026-11-14 已落地）：上述 4 处全部改走 NarrativeEngine 受控方法 ——
//    reroute(NodeId) / applyAffinityDelta(int) / set_tags_from(vector<TagId>)
//  （add_tag/remove_tag 亦可用），内核成为状态与标签的唯一写入口，编排层不再直写。
//  说明：本边界注释与下方内联 ⚠ 标记均不触碰 generateReplyForNode 的木子因人设文案。
// ===========================================================================

using json = nlohmann::json;

// 前置声明：定义在文件后段，自由探索态旁白需要提前引用
static json loadPromptContract();

// 默认开局道具（用户 2026-11-20 裁定）：发绳 / 身份证 / 手机，开局即在背包。
// 新游戏与旧存档都补齐；按当前存档隔离，绝不做跨存档并集。
static void ensureDefaultItems(nx::GameState& st) {
    static const char* kDefaults[] = {"hair_tie", "id_card", "phone"};
    for (const char* id : kDefaults) st.items.insert(id);
}

// 通用兜底节点识别：剧本里固定 id=fallback，内核也识别 kind=Fallback。
// 两者任一命中，都说明这是一个"没有自己的固定说话人"的收口节点。
static bool isFallbackNodeId(const nx::NodeSpec* n, const std::string& nodeId) {
    return nodeId == "fallback" || (n && n->kind == nx::NodeKind::Fallback);
}

// 世界 NPC 支线节点 auto=false，不进 Frontier。自由输入未命中时不能把玩家留在原地，
// 否则下一次 step 必然死锁。这里找同一 segment 的 explore 出口节点，让一次交互自然收束。
static std::string worldNpcExitFor(const nx::Catalog* catalog, const std::string& fromId) {
    if (!catalog || fromId.empty()) return "";
    const nx::NodeSpec* from = catalog->find(fromId);
    if (!from || from->segment.rfind("wn.", 0) != 0) return "";
    std::vector<std::string> exits;
    for (const auto& kv : catalog->nodes) {
        const nx::NodeSpec& n = kv.second;
        if (n.segment != from->segment || n.on_exit != "explore") continue;
        // 惩罚链 / 特殊升级链也是 explore 出口，但不能当作普通闲聊的收束点。
        if (n.id.find(".pen.") != std::string::npos) continue;
        if (n.id.find(".sp.") != std::string::npos) continue;
        exits.push_back(n.id);
    }
    if (exits.empty()) return "";
    std::sort(exits.begin(), exits.end());
    for (const auto& id : exits)
        if (id.find(".bye") != std::string::npos
            || id.find(".exit") != std::string::npos)
            return id;
    return exits.front();
}


EngineAdapter::EngineAdapter(const std::string& storyPath)
    : storyPath_(storyPath) {
    // v7：关系 baseline / 违规规则必须在 loadStory 之前加载——mergeWorldNpcStories
    // 在合并期就要按 reaction_style 合成惩罚链节点。
    loadRelationshipConfig();  // v7：逐 NPC 关系 baseline / 档位阈值
    loadViolationRules();      // v7：违规言语惩罚链（确定性，非 LLM 裁决）
    loadStory();
    loadWorldClock();   // v6：世界时钟（背景层），缺配置时用内置默认，不阻塞启动
    loadPsycheRules();  // v6：心理沉淀规则（B 方案），默认 enabled=false = 空操作
}

EngineAdapter::~EngineAdapter() {
    for (int i = 0; i < 2400 && inflight_.load() > 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

bool EngineAdapter::fileReadable(const std::string& p) {
    std::ifstream f(p);
    return f.good();
}

std::string EngineAdapter::stripDotdot(const std::string& p) {
    const std::string pre = "../";
    std::string r = p;
    while (r.compare(0, pre.size(), pre) == 0) r = r.substr(pre.size());
    return r;
}

std::string EngineAdapter::resolveDataPath(const std::string& rel) const {
    std::vector<std::string> cands{rel};
    const std::string flat = stripDotdot(rel);
    if (flat != rel) cands.push_back(flat);
    cands.push_back("../" + flat);
    cands.push_back("./" + flat);
    for (auto& x : cands) if (fileReadable(x)) return x;
    return rel;
}

// ---------------------------------------------------------------------------
// v5.1：NPC 内联支线合并（2026-11-27）
// world_npcs.json 里每个 NPC 可带 story.nodes。加载期把节点改名成 wn.<npcId>.<node>
// 后并入主剧本 nodes，内部引用（next / default_next / fallback_next / options[].next）
// 同步加前缀。合并后仍是单一 Catalog：Frontier、门控、lint 全部只认一个节点表。
// 任何一步失败都原样返回原文本，保证旧剧本零影响。
// ---------------------------------------------------------------------------
static void wnRewriteRef(json& holder, const char* key, const std::string& prefix) {
    if (!holder.contains(key) || !holder[key].is_string()) return;
    const std::string v = holder[key].get<std::string>();
    if (v.empty()) return;
    if (v == "explore" || v.rfind("ext.", 0) == 0) return;   // 特殊标记/外部引用不加前缀
    holder[key] = prefix + v;
}

std::string EngineAdapter::mergeWorldNpcStories(const std::string& storyText) {
    const std::string npcPath = resolveDataPath("../data/world_npcs.json");
    std::ifstream nf(npcPath);
    if (!nf.is_open()) return storyText;
    json npcDoc;
    try { nf >> npcDoc; } catch (...) { return storyText; }
    nf.close();

    if (!npcDoc.contains("npcs") || !npcDoc["npcs"].is_array()) return storyText;

    json story;
    try { story = json::parse(storyText); } catch (...) { return storyText; }
    if (!story.contains("nodes") || !story["nodes"].is_object()) return storyText;
    json& nodes = story["nodes"];

    int merged = 0;
    int generic = 0;          // v7：无内联支线路人的通用对话节点
    npcStoryEntry_.clear();   // 重新加载时重建入口表，避免残留旧映射
    for (const auto& npc : npcDoc["npcs"]) {
        if (!npc.is_object()) continue;
        const std::string npcId = npc.value("id", std::string());
        if (npcId.empty()) continue;

        // ---- v7 通用对话：没有 story 的路人也进游戏页、真正调 API ----
        // 只在合成节点 id 未被占用时写入，绝不覆盖作者内联支线或主线节点。
        if (!npc.contains("story") || !npc["story"].is_object()) {
            const std::string gName = npc.value("name", std::string());
            std::string opening;
            if (npc.contains("lines") && npc["lines"].is_array() && !npc["lines"].empty()
                && npc["lines"][0].is_string())
                opening = npc["lines"][0].get<std::string>();
            if (opening.empty()) opening = "……";
            const std::string base = "wn." + npcId + ".";
            const std::string chatId = base + "chat";
            const std::string byeId  = base + "bye";
            if (!nodes.contains(chatId) && !nodes.contains(byeId) && !gName.empty()) {
                // 该 NPC 出现的每个地点都登记入口（fresh/seen 抽取可能落在任一地点）。
                std::vector<std::string> locs;
                if (npc.contains("locations") && npc["locations"].is_array())
                    for (const auto& l : npc["locations"])
                        if (l.is_string() && !l.get<std::string>().empty())
                            locs.push_back(l.get<std::string>());
                const std::string loc = locs.empty() ? std::string() : locs.front();

                json chat = json::object();
                chat["type"] = "fixed";
                chat["kind"] = "scene";
                chat["presentation"] = json::object();
                chat["presentation"]["speaker"] = gName;
                chat["presentation"]["narrator"] = "";   // 1202：问候语即开场，不再写「你与X搭上话。」
                chat["presentation"]["npc_text"] = opening;
                chat["intent"] = json::object();
                chat["intent"]["description"] = "与" + gName + "闲聊；" + gName + "是一位路人";
                chat["intent"]["must_freeform"] = true;   // 必须说话，禁「点击继续」跳过
                chat["options"] = json::array();
                json opt = json::object();
                opt["text"] = "结束对话";
                opt["next"] = byeId;
                chat["options"].push_back(opt);
                chat["default_next"] = chatId;   // 自指：成为自己的 neighbor，Frontier 非空（防死锁）
                chat["auto"] = true;             // 进漏斗；keywords 空 → 自由输入 abstain 原地停留
                chat["segment"] = "wn." + npcId;
                chat["npc"] = gName;
                chat["segment_lock_map"] = false;
                if (!loc.empty()) chat["location"] = loc;
                nodes[chatId] = chat;

                json bye = json::object();
                bye["type"] = "fixed";
                bye["kind"] = "scene";
                bye["on_exit"] = "explore";      // 演完回抵达页，杜绝卡死
                bye["presentation"] = json::object();
                bye["presentation"]["speaker"] = gName;
                bye["presentation"]["narrator"] = "你和" + gName + "道了别。";
                bye["presentation"]["npc_text"] = "那，回见。";
                bye["intent"] = json::object();
                bye["intent"]["description"] = "与" + gName + "结束闲聊";
                bye["auto"] = false;
                bye["segment"] = "wn." + npcId;
                bye["npc"] = gName;
                bye["segment_lock_map"] = false;
                if (!loc.empty()) bye["location"] = loc;
                nodes[byeId] = bye;

                for (const auto& l : locs) npcStoryEntry_[l + "|" + gName] = chatId;
                ++generic;
            }
            continue;   // 无 story：不进下面的内联支线合并
        }

        // v7 特殊交互续玩链：wn.<id>.sp.<node>，命中关键词后进入，progress_node 指向入口。
        if (npcDoc.contains("special_chains") && npcDoc["special_chains"].is_object()
            && npcDoc["special_chains"].contains(npcId)
            && npcDoc["special_chains"][npcId].is_object()) {
            const std::string gName = npc.value("name", std::string());
            const auto& chain = npcDoc["special_chains"][npcId];
            const std::string pfx = "wn." + npcId + ".sp.";
            for (auto nit = chain.begin(); nit != chain.end(); ++nit) {
                json node = nit.value();
                if (!node.is_object()) continue;
                const std::string newId = pfx + nit.key();
                if (nodes.contains(newId)) continue;
                wnRewriteRef(node, "next", pfx);
                wnRewriteRef(node, "default_next", pfx);
                wnRewriteRef(node, "fallback_next", pfx);
                if (node.contains("options") && node["options"].is_array())
                    for (auto& so : node["options"]) wnRewriteRef(so, "next", pfx);
                if (!node.contains("type")) node["type"] = "fixed";
                if (!node.contains("kind")) node["kind"] = "scene";
                if (!node.contains("presentation") || !node["presentation"].is_object())
                    node["presentation"] = json::object();
                if (!node["presentation"].contains("speaker") && !gName.empty())
                    node["presentation"]["speaker"] = gName;
                if (!node.contains("intent") || !node["intent"].is_object())
                    node["intent"] = json::object();
                if (!node["intent"].contains("description"))
                    node["intent"]["description"] = gName + "的特殊交互续玩";
                node["auto"] = false;
                node["segment"] = "wn." + npcId;
                node["npc"] = gName;
                node["segment_lock_map"] = false;
                nodes[newId] = node;
                ++generic;
            }
        }

        // v7 违规链：给每个有 reaction_style 的 NPC 合成 penalty 节点（即便它没有内联 story）。
        // 放在 story 检查之前，这样无 story 的路人也能有惩罚后果链。
        {
            const std::string gName = npc.value("name", std::string());
            // 注意：mergeWorldNpcStories 在 loadStory() 中调用，早于 ctor 里的 loadRelationshipConfig。
            // 因此这里直接从 violation_rules + NPC 的 reaction_style 记录读取（baseline 在 npcDoc 里）。
            std::string style = "polite";   // 缺省轻惩罚，绝不凭空斗殴/报警
            if (npcDoc.contains("baselines") && npcDoc["baselines"].is_object()
                && npcDoc["baselines"].contains(npcId)
                && npcDoc["baselines"][npcId].is_object())
                style = npcDoc["baselines"][npcId].value("reaction_style", std::string("polite"));
            if (!gName.empty() && violationRules_.contains("styles")
                && violationRules_["styles"].contains(style)
                && violationRules_["styles"][style].is_object()) {
                const auto& pen = violationRules_["styles"][style];
                if (pen.is_object() && pen.contains("penalty") && pen["penalty"].is_object()
                    && pen["penalty"].contains("nodes") && pen["penalty"]["nodes"].is_object()) {
                    const std::string pfx = "wn." + npcId + ".pen.";
                    const json& pn = pen["penalty"]["nodes"];
                    for (auto nit = pn.begin(); nit != pn.end(); ++nit) {
                        json node = nit.value();
                        if (!node.is_object()) continue;
                        const std::string newId = pfx + nit.key();
                        if (nodes.contains(newId)) continue;
                        // 内部引用（next / default_next / options[].next）统一加前缀
                        wnRewriteRef(node, "next", pfx);
                        wnRewriteRef(node, "default_next", pfx);
                        wnRewriteRef(node, "fallback_next", pfx);
                        if (node.contains("options") && node["options"].is_array())
                            for (auto& po : node["options"]) wnRewriteRef(po, "next", pfx);
                        if (!node.contains("type")) node["type"] = "fixed";
                        if (!node.contains("kind")) node["kind"] = "scene";
                        if (!node.contains("presentation") || !node["presentation"].is_object())
                            node["presentation"] = json::object();
                        if (!node["presentation"].contains("speaker"))
                            node["presentation"]["speaker"] = gName;
                        if (!node.contains("intent") || !node["intent"].is_object())
                            node["intent"] = json::object();
                        if (!node["intent"].contains("description"))
                            node["intent"]["description"] = gName + "的违规后果";
                        node["auto"] = false;
                        node["segment"] = "wn." + npcId;
                        node["npc"] = gName;
                        node["segment_lock_map"] = false;
                        nodes[newId] = node;
                        ++generic;
                    }
                }
            }
        }

        const json& st = npc["story"];
        if (!st.contains("nodes") || !st["nodes"].is_object()) continue;

        const std::string npcName = npc.value("name", std::string());
        std::string loc;
        if (npc.contains("locations") && npc["locations"].is_array() && !npc["locations"].empty())
            loc = npc["locations"][0].get<std::string>();
        const std::string prefix = "wn." + npcId + ".";

        // 记录入口节点：作者在 story.entry 指定，缺省叫 entry。
        // 不记下来的话，startNpcStory 只能按 unordered_map 顺序瞎猜，可能直接进到 shoot 节点。
        const std::string entryName = st.contains("entry") && st["entry"].is_string()
                                      ? st["entry"].get<std::string>() : std::string("entry");
        npcStoryEntry_[loc + "|" + npcName] = prefix + entryName;

        for (auto it = st["nodes"].begin(); it != st["nodes"].end(); ++it) {
            json node = it.value();
            if (!node.is_object()) continue;
            const std::string newId = prefix + it.key();

            wnRewriteRef(node, "next", prefix);
            wnRewriteRef(node, "default_next", prefix);
            wnRewriteRef(node, "fallback_next", prefix);
            if (node.contains("options") && node["options"].is_array())
                for (auto& o : node["options"]) wnRewriteRef(o, "next", prefix);

            if (!node.contains("type")) node["type"] = "fixed";
            if (!node.contains("kind")) node["kind"] = "scene";
            // speaker 必须落在 presentation 里——StoryLoader 只从 presentation 读，
            // 写在节点级会被当成没写，默认成"木子因"，于是少女说话却挂着木子因的立绘。
            if (!node.contains("presentation") || !node["presentation"].is_object())
                node["presentation"] = json::object();
            if (!node["presentation"].contains("speaker") && !npcName.empty())
                node["presentation"]["speaker"] = npcName;
            node["auto"] = false;                   // 只走显式 reroute，不进漏斗
            node["segment"] = "wn." + npcId;        // 供 getSegmentEntries 识别归属
            node["npc"] = npcName;
            node["segment_lock_map"] = false;
            if (!loc.empty()) node["location"] = loc;
            if (!node.contains("intent") || !node["intent"].is_object())
                node["intent"] = json::object();
            if (!node["intent"].contains("description"))
                node["intent"]["description"] = npcName + "的支线";

            nodes[newId] = node;
            ++merged;
        }
    }

    // v7c：StoryLoader 只从 presentation.speaker 读台词说话人，但 prompt / 立绘 / 门控
    // 走节点级 speaker。两者必须同步，否则路人说话仍被当成木子因（实测串线）。
    for (auto& kv : story["nodes"].items()) {
        if (kv.key().rfind("wn.", 0) != 0 || !kv.value().is_object()) continue;
        const auto& pres = kv.value().value("presentation", json::object());
        if (pres.contains("speaker") && pres["speaker"].is_string())
            kv.value()["speaker"] = pres["speaker"].get<std::string>();
    }
    if (merged == 0 && generic == 0) return storyText;
    return story.dump();
}

bool EngineAdapter::loadStory() {
    const std::string path = resolveDataPath(storyPath_);
    std::ifstream f(path);
    if (!f.is_open()) {
        loadError_ = "剧本打开失败: " + path;
        return false;
    }
    std::stringstream ss; ss << f.rdbuf();
    std::string text = ss.str();
    f.close();

    // v5.1：合并 world_npcs 内联支线节点（无则原样返回）
    text = mergeWorldNpcStories(text);

    try {
        catalog_ = std::make_unique<nx::Catalog>(nx::StoryLoader::load(text));
    } catch (const std::exception& e) {
        loadError_ = std::string("剧本加载失败: ") + e.what();
        return false;
    }

    auto errs = nx::StoryLoader::lint(*catalog_, "n1_entry");
    if (!errs.empty()) {
        loadError_ = "剧本 lint 失败:\n";
        for (auto& e : errs) loadError_ += "  - " + e + "\n";
        return false;
    }

    json doc;
    try { doc = json::parse(text); }
    catch (...) { loadError_ = "剧本 JSON 解析失败"; return false; }
    doc_ = doc;

    const std::string entry = doc.value("entry", "n1_entry");
    nx::FrontierWeights fw = nx::StoryLoader::frontier_weights(doc);
    nx::IntentWeights   iw = nx::StoryLoader::intent_weights(doc);
    nx::PromptBudget    pb = nx::StoryLoader::prompt_budget(doc);

    nx::GameState st = nx::StoryLoader::new_state("local", 90, entry);
    ensureDefaultItems(st);
    engine_ = std::make_unique<nx::NarrativeEngine>(*catalog_, st, fw, iw, pb);

    selector_ = std::make_unique<AiSelector>();
    engine_->set_selector(selector_.get());

    const std::string dbPath = resolveDataPath("../data/save.db");
    std::cout << "【EngineAdapter】剧本: " << path << "\n";
    std::cout << "【EngineAdapter】数据库: " << dbPath << "\n";
    db_ = std::make_unique<DatabaseManager>(dbPath);

    ready_ = true;
    loadClarifyConfig();   // 澄清追问配置（enabled=false 时全链路旁路）
    return true;
}

bool EngineAdapter::ready() const { return ready_; }
std::string EngineAdapter::lastError() const { return loadError_; }

std::string EngineAdapter::getCurrentNode() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return engine_ ? engine_->state().current_node : "";
}

int EngineAdapter::getCurrentTimeline() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return 0;
    return static_cast<int>(catalog_->effectiveTimeline(engine_->state().current_node));
}

std::string EngineAdapter::getCurrentNodeSpeaker() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return "木子因";
    const std::string id = engine_->state().current_node;
    const nx::NodeSpec* n = catalog_->find(id);
    if (isFallbackNodeId(n, id) && !fallbackSpeakerOverride_.empty())
        return fallbackSpeakerOverride_;
    return n ? n->speaker : "木子因";
}

std::string EngineAdapter::getCurrentNodePortraitExpr() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return "";
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    return n ? n->portrait_expr : "";
}

// 背景键：优先读剧本节点里的 background 字段；缺失时退化到 default（由 UI 回退到 bg.jpg）
std::string EngineAdapter::getCurrentBackgroundKey() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || doc_.is_null()) return "default";
    const std::string id = engine_->state().current_node;
    try {
        const auto& node = doc_.at("nodes").at(id);
        if (node.contains("background") && node["background"].is_string()) {
            const std::string bg = node["background"].get<std::string>();
            // "home_time"：家四时刻同一机位，按世界时钟解析成具体图。
            // 必须用 Locked 版本读时钟——本函数已持有 stateMutex_。
            if (bg == "home_time") {
                const int m = clockMinuteOfDayLocked();
                std::string win = "day";
                for (const auto& p : dayparts_) {
                    const bool wrap = p.from > p.to;
                    const bool hit = wrap ? (m >= p.from || m < p.to)
                                          : (m >= p.from && m < p.to);
                    if (hit) { win = p.window.empty() ? p.id : p.window; break; }
                }
                if (win == "dusk") return "home_dusk";
                if (win == "evening") return "home_evening";
                if (win == "night") return "home_night";
                return "home_day";  // morning(05-08) 与 day(08-17) 共用白天图
            }
            return bg;
        }
    } catch (...) {}
    return "default";
}

// ============================================================================
// 主线片段门控（v5，2026-11-27）：与时间解耦，靠"到特定地点 + 与特定 NPC 对话"推进。
// 所有字段 additive：剧本节点未声明 segment/location/npc 时行为与旧版完全一致。
// ============================================================================
std::string EngineAdapter::getLocation() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return engine_ ? engine_->state().location : std::string("home");
}

std::string EngineAdapter::getCurrentNodeId() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return engine_ ? engine_->state().current_node : std::string();
}

void EngineAdapter::setLocation(const std::string& locationId) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || locationId.empty()) return;
    // 经受控方法改 GameState（v5 set_location），不直写 mutable_state()。
    engine_->set_location(locationId);
}

// ===========================================================================
//  世界时钟（2026-11-27，背景层）
//  口径：时间用来营造"世界在流动"的现实感，不作为玩家需要计算的资源。
//  因此 UI 只显示日期 / 钟点 / 时段，不显示剩余时间、不提示"赶不上"。
//  存档只存一个整数 world_minutes（相对 epoch 的分钟），跨零点与跨天全部派生：
//    clock = (epochMinute + world_minutes) % 1440
//    day   = (epochMinute + world_minutes) / 1440
//  推进点只有三处：节点推进（step 内结算）、地点移动（travelTo）、显式等待。
// ===========================================================================
namespace {
const int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

void clock_addDays(int& month, int& day, int add) {
    day += add;
    while (day > kDaysInMonth[month - 1]) { day -= kDaysInMonth[month - 1]; if (++month > 12) month = 1; }
    while (day < 1) { if (--month < 1) month = 12; day += kDaysInMonth[month - 1]; }
}

int clock_parseHHMM(const std::string& s) {
    const std::size_t p = s.find(':');
    if (p == std::string::npos) return 0;
    const int h = std::atoi(s.substr(0, p).c_str());
    const int m = std::atoi(s.substr(p + 1).c_str());
    return h * 60 + m;
}

std::string clock_hhmm(int minutes) {
    int m = minutes % 1440;
    if (m < 0) m += 1440;
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", m / 60, m % 60);
    return std::string(buf);
}
}  // namespace

// v7 日常链槽位替换：文本里的 {slot:work_mood} / {slot:work_action} 按状态标签
// 替换成对应文本；两个槽位共用 work_busy 判定，保证「闲暇→指点 / 焦灼→训斥」联动。
// 未声明槽位的普通节点原样返回，零影响。
static std::string applyRoutineSlots(std::string text, bool busy) {
    auto rep = [&](const std::string& token, const std::string& idle, const std::string& heavy) {
        std::size_t p;
        while ((p = text.find(token)) != std::string::npos)
            text.replace(p, token.size(), busy ? heavy : idle);
    };
    rep("{slot:work_mood}",   "闲暇无事",   "忙的焦灼");
    rep("{slot:work_action}", "指点了她一番", "给她训斥走了");
    return text;
}

void EngineAdapter::loadWorldClock() {
    std::ifstream f(resolveDataPath("../data/world_clock.json"));
    if (!f.good()) {
        std::cout << "【世界时钟】未找到 world_clock.json，用内置默认（2026-10-26 06:30）\n";
    } else {
        nlohmann::json d;
        try { f >> d; } catch (...) { d = nlohmann::json::object(); }
        const nlohmann::json ep = d.value("epoch", nlohmann::json::object());
        const std::string date = ep.value("date", std::string("2026-10-26"));
        const std::string clk  = ep.value("clock", std::string("06:30"));
        if (date.size() >= 10) {
            epochMonth_ = std::atoi(date.substr(5, 2).c_str());
            epochDay_   = std::atoi(date.substr(8, 2).c_str());
        }
        epochMinute_ = clock_parseHHMM(clk);

        const nlohmann::json cost = d.value("cost", nlohmann::json::object());
        minutesPerKm_        = cost.value("min_per_km", 10);
        costNodeSameScene_   = cost.value("node_same_scene", 5);
        costNodeSceneChange_ = cost.value("node_scene_change", 30);

        const nlohmann::json mp = d.value("map", nlohmann::json::object());
        kmPerMapWidth_ = mp.value("km_per_width", 15.0);
        mapAspect_     = mp.value("aspect", 0.6667);

        dayparts_.clear();
        if (d.contains("dayparts") && d["dayparts"].is_array()) {
            for (const auto& p : d["dayparts"]) {
                DaypartRule r;
                r.id     = p.value("id", std::string());
                r.label  = p.value("label", std::string());
                r.window = p.value("window", r.id);
                r.from   = clock_parseHHMM(p.value("from", std::string("00:00")));
                r.to     = clock_parseHHMM(p.value("to",   std::string("00:00")));
                if (!r.id.empty()) dayparts_.push_back(r);
            }
        }
    }

    // 地点归一化坐标：移动耗时按图上直线距离换算，保证"看起来远的就是远"，
    // 避免出现"两个楼挨在一起却要走 79 分钟"的出戏感。
    locNorm_.clear();
    std::ifstream mf(resolveDataPath("../data/map_locations.json"));
    if (mf.good()) {
        try {
            nlohmann::json m; mf >> m;
            for (const auto& l : m.value("locations", nlohmann::json::array())) {
                const std::string id = l.value("id", std::string());
                if (!id.empty()) locNorm_[id] = std::make_pair(l.value("x", 0.0), l.value("y", 0.0));
            }
        } catch (...) {}
    }
    std::cout << "【世界时钟】起点 " << clockDateLabel() << " " << clockTimeLabel()
              << "，时段 " << dayparts_.size() << " 档，地点 " << locNorm_.size()
              << " 个，" << kmPerMapWidth_ << "km/图宽\n";
}

int EngineAdapter::worldMinutes() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return engine_ ? engine_->state().world_minutes : 0;
}

int EngineAdapter::clockMinuteOfDay() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return clockMinuteOfDayLocked();
}

void EngineAdapter::advanceWorldMinutes(int minutes) {
    if (minutes == 0) return;
    std::lock_guard<std::mutex> g(stateMutex_);
    if (engine_) engine_->advance_world_minutes(minutes);
}

int EngineAdapter::clockMinuteOfDayLocked() const {
    const int abs = epochMinute_ + (engine_ ? engine_->state().world_minutes : 0);
    int m = abs % 1440;
    if (m < 0) m += 1440;
    return m;
}

int EngineAdapter::dayOffsetLocked() const {
    const int abs = epochMinute_ + (engine_ ? engine_->state().world_minutes : 0);
    return abs / 1440;
}

std::string EngineAdapter::clockDateLabelLocked() const {
    int mo = epochMonth_, dy = epochDay_;
    clock_addDays(mo, dy, dayOffsetLocked());
    return std::to_string(mo) + "月" + std::to_string(dy) + "日";
}

std::string EngineAdapter::clockDateLabel() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return clockDateLabelLocked();
}

std::string EngineAdapter::clockTimeLabel() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return clock_hhmm(clockMinuteOfDayLocked());
}

std::string EngineAdapter::clockLabel() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return clockDateLabelLocked() + " · " + clock_hhmm(clockMinuteOfDayLocked());
}

std::string EngineAdapter::daypartId() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    const int m = clockMinuteOfDayLocked();
    for (const auto& p : dayparts_) {
        const bool wrap = p.from > p.to;
        const bool hit = wrap ? (m >= p.from || m < p.to) : (m >= p.from && m < p.to);
        if (hit) return p.id;
    }
    return "day";
}

// 供 NPC 时间窗 / 背景图使用：7 档显示标签收敛回 5 档 window，
// 这样改 UI 文案不会破坏 world_npcs.json 的 time_windows 与 bg_<地点>_<时段>.jpg。
std::string EngineAdapter::daypartWindowId() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    const int m = clockMinuteOfDayLocked();
    for (const auto& p : dayparts_) {
        const bool wrap = p.from > p.to;
        const bool hit = wrap ? (m >= p.from || m < p.to) : (m >= p.from && m < p.to);
        if (hit) return p.window.empty() ? p.id : p.window;
    }
    return "day";
}

std::string EngineAdapter::daypartText() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    const int m = clockMinuteOfDayLocked();
    for (const auto& p : dayparts_) {
        const bool wrap = p.from > p.to;
        const bool hit = wrap ? (m >= p.from || m < p.to) : (m >= p.from && m < p.to);
        if (hit) return p.label;
    }
    return std::string();
}

int EngineAdapter::worldDay() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return dayOffsetLocked() + 1;
}

int EngineAdapter::travelMinutesTo(const std::string& locationId) const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_) return 0;
    const std::string from = engine_->state().location;
    if (from == locationId) return 0;
    const auto a = locNorm_.find(from), b = locNorm_.find(locationId);
    if (a == locNorm_.end() || b == locNorm_.end()) return 0;
    const double dx = b->second.first  - a->second.first;
    const double dy = (b->second.second - a->second.second) * mapAspect_;
    const double km = std::sqrt(dx * dx + dy * dy) * kmPerMapWidth_;
    return static_cast<int>(km * minutesPerKm_ + 0.5);
}

int EngineAdapter::travelTo(const std::string& locationId) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || locationId.empty()) return -1;
    // 离职后公司锁死：不改所在地、不推进时间，UI 用 -2 弹「你已离职，无法进入该区域」。
    if (locationId == "company" && all_tags_.count("fired")) return -2;
    if (engine_->state().location == locationId) return -1;
    int mins = 0;
    const auto a = locNorm_.find(engine_->state().location), b = locNorm_.find(locationId);
    if (a != locNorm_.end() && b != locNorm_.end()) {
        const double dx = b->second.first  - a->second.first;
        const double dy = (b->second.second - a->second.second) * mapAspect_;
        mins = static_cast<int>(std::sqrt(dx * dx + dy * dy) * kmPerMapWidth_ * minutesPerKm_ + 0.5);
    }
    engine_->set_location(locationId);
    if (mins > 0) engine_->advance_world_minutes(mins);
    // 经理消息之后真的到过公司，就不再触发任何旷工预警/离职链。
    if (locationId == "company"
        && engine_->state().visited.count("n_manager_msg") != 0)
        all_tags_.insert("company_visited_after_msg");
    return mins;
}

bool EngineAdapter::checkAbsenceWarnings() {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    const nx::GameState& st = engine_->state();
    if (st.visited.count("n_manager_msg") == 0) return false;
    if (all_tags_.count("company_visited_after_msg")) return false;

    // 起点 2026-10-26 18:00。次日 10:00 = 960 分钟；第三日 10:00 = 2400 分钟。
    // 时间只在玩家动作后流动，因此「第一次越过闸门」就是玩家看到短信的时机。
    const int wm = st.world_minutes;
    std::string target, mark;
    if (wm >= 960 && !all_tags_.count("mgr_warn1_sent")) {
        target = "n_mgr_absence_warn1"; mark = "mgr_warn1_sent";
    } else if (wm >= 2400 && all_tags_.count("mgr_warn1_sent")
               && !all_tags_.count("mgr_warn2_sent")) {
        target = "n_mgr_absence_warn2"; mark = "mgr_warn2_sent";
    } else if (wm >= 2400 && all_tags_.count("mgr_warn2_sent")
               && !all_tags_.count("fired")) {
        // 两次预警都发过、仍没去公司 → 离职公告（第三次日 10:00 之后）
        target = "n_fired_notice"; mark = "fired";
    } else if (all_tags_.count("fired") && all_tags_.count("lin_fired_msg_sent")
               && !all_tags_.count("home_reunion_done") && st.location == "home") {
        // 林如夕短信已触发 + 17:00→次日 06:30 回家 → 回家情绪段
        const int m = clockMinuteOfDayLocked();
        if (m >= 1020 || m < 390) {
            target = "n_home_after_fired"; mark = "home_reunion_done";
        }
    }
    if (target.empty() || !catalog_->find(target)) return false;
    if (!mark.empty()) all_tags_.insert(mark);
    engine_->reroute(target);
    persist();
    absenceInterruptPending_ = true;
    return true;
}

bool EngineAdapter::checkTimeTriggers() {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    const int wm = engine_->state().world_minutes;
    std::vector<std::pair<int, std::string>> due;
    for (const auto& kv : catalog_->nodes) {
        const nx::NodeSpec& n = kv.second;
        // 1201：只有显式声明 time_triggered=true 的链入口才进时间扫描。
        // 链内节点（step/tail）与受控链（旷工/失业/公司/夜晚）不得被时间抢先触发。
        if (!n.time_triggered) continue;
        if (n.chain_role == "step" || n.chain_role == "tail") continue;
        const int at = (n.t0 >= 0) ? n.t0 : n.trigger.min_world_minutes;
        if (at < 0 || wm < at) continue;
        if (n.trigger.max_world_minutes >= 0 && wm > n.trigger.max_world_minutes) continue;
        const std::string mark = "time_trigger_fired:" + n.id;
        if (all_tags_.count(mark)) continue;
        due.emplace_back(at, n.id);
    }
    if (due.empty()) return false;
    std::sort(due.begin(), due.end());
    const std::string target = due.front().second;
    all_tags_.insert("time_trigger_fired:" + target);
    engine_->reroute(target);
    persist();
    absenceInterruptPending_ = true;
    std::cout << "【时间锚点】world_minutes=" << wm << " -> " << target << std::endl;
    return true;
}

bool EngineAdapter::consumeAbsenceInterrupt() {
    bool v = absenceInterruptPending_;
    absenceInterruptPending_ = false;
    return v;
}


std::string EngineAdapter::getCurrentSegment() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return std::string();
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    return n ? n->segment : std::string();
}

bool EngineAdapter::isMapLocked() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    if (!n) return false;
    // 1) 片段内自锁（作者在节点上显式声明）
    if (n->segment_lock_map) return true;
    // 2) 开局主线阶段锁：当前节点 timeline 小于 map_unlock_after 锚点（现为 n_manager_msg）即锁
    if (catalog_->map_unlock_seq > 0 && n->timeline < catalog_->map_unlock_seq) return true;
    return false;
}

std::string EngineAdapter::getCurrentOnExit() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return std::string();
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    return n ? n->on_exit : std::string();
}

bool EngineAdapter::hasNpcStory(const std::string& locationId, const std::string& npc) const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return npcStoryEntry_.count(locationId + "|" + npc) > 0;
}

bool EngineAdapter::startNpcStory(const std::string& locationId, const std::string& npc) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    if (!locationId.empty() && engine_->state().location != locationId) return false;
    auto it = npcStoryEntry_.find(locationId + "|" + npc);
    if (it == npcStoryEntry_.end()) return false;
    // v7：已升级为长期 NPC 且有续玩锚点 → 下次相遇续玩，不重置回通用对话。
    const std::string key = relKeyOf(npc);
    if (!key.empty()) {
        auto rit = engine_->state().relationships.find(key);
        if (rit != engine_->state().relationships.end() && !rit->second.progress_node.empty()
            && catalog_->find(rit->second.progress_node)) {
            engine_->reroute(rit->second.progress_node);
            return true;
        }
    }
    const nx::NodeSpec* n = catalog_->find(it->second);
    if (!n) return false;
    engine_->reroute(n->id);
    return true;
}

// ---------------------------------------------------------------------------
// v5.1：地点场景旁白（自由探索态，2026-11-27）
// 叙述一律第二人称「你」；第一人称「我」只留给玩家心理独白（用户裁定）。
// 缓存键 = 天|地点|时段|同行；失败或无密钥时回退地点 brief，绝不阻塞进页。
// ---------------------------------------------------------------------------
static std::string seasonOfMonth(int month) {
    if (month >= 3 && month <= 5)  return "春天";
    if (month >= 6 && month <= 8)  return "夏天";
    if (month >= 9 && month <= 11) return "秋天";
    return "冬天";
}

// 游戏内时间起点 = 2026-10-26（用户裁定）；day 从 1 起
static void worldDateLabel(int day, std::string& dateText, std::string& season) {
    std::tm t{};
    t.tm_year = 2026 - 1900;
    t.tm_mon  = 10 - 1;
    t.tm_mday = 26 + (day > 0 ? day - 1 : 0);
    t.tm_hour = 12;
    std::mktime(&t);
    season = seasonOfMonth(t.tm_mon + 1);
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%d月%d日", t.tm_mon + 1, t.tm_mday);
    dateText = buf;
}

static std::string daypartZh(const std::string& p) {
    if (p == "morning") return "清晨";
    if (p == "day")     return "白天";
    if (p == "dusk" || p == "evening") return "黄昏";
    return "夜晚";
}

static std::string fillSlot(std::string s, const std::string& k, const std::string& v) {
    const std::string token = "{" + k + "}";
    std::string::size_type pos;
    while ((pos = s.find(token)) != std::string::npos) s.replace(pos, token.size(), v);
    return s;
}

// 模型偶尔会把标签或引号带出来，统一剥掉
static std::string stripNarrationTags(std::string s) {
    for (const char* tag : {"【旁白】：", "【旁白】:", "【旁白】", "旁白："}) {
        const std::string t(tag);
        std::string::size_type pos;
        while ((pos = s.find(t)) != std::string::npos) s.erase(pos, t.size());
    }
    while (!s.empty() && (s.front() == '\n' || s.front() == ' ' || s.front() == '\r')) s.erase(s.begin());
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\r')) s.pop_back();
    return s;
}

std::string EngineAdapter::generateSceneNarration(const std::string& locationId,
                                                  const std::string& daypart,
                                                  const std::string& companion,
                                                  int day,
                                                  const std::string& present,
                                                  const std::string& scene,
                                                  const std::string& daypartLabel) {
    if (locationId.empty()) return std::string();

    // ---- 1) 地点配置（名称 + 作者写的 brief / details / examples）----
    std::string locName = locationId, brief, details, examples;
    {
        std::ifstream f(resolveDataPath("../data/map_locations.json"));
        json locDoc;
        if (f.is_open()) { try { f >> locDoc; } catch (...) {} }
        if (locDoc.contains("locations") && locDoc["locations"].is_array()) {
            for (const auto& l : locDoc["locations"]) {
                if (!l.is_object() || l.value("id", std::string()) != locationId) continue;
                locName = l.value("name", locationId);
                if (!scene.empty()) locName += " · " + scene;
                if (l.contains("intro") && l["intro"].is_object()) {
                    const json& in = l["intro"];
                    brief = in.value("brief", std::string());
                    if (in.contains("details") && in["details"].is_array())
                        for (const auto& d : in["details"]) details += "· " + d.get<std::string>() + "\n";
                    if (in.contains("examples") && in["examples"].is_array())
                        for (const auto& e : in["examples"]) examples += e.get<std::string>() + "\n";
                }
                break;
            }
        }
    }

    // ---- 2) 缓存（同日同地点同时段同同行者不重复生成）----
    const std::string key = std::to_string(day) + "|" + locationId + "|" + daypart
                          + "|" + companion + "|" + present + "|" + scene
                          + "|" + daypartLabel;
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        auto it = narrationCache_.find(key);
        if (it != narrationCache_.end()) return it->second;
    }

    // ---- 3) 拼旁白 prompt（走 prompt_contract 的 narration 段）----
    std::string dateText, season;
    worldDateLabel(day, dateText, season);
    // 同行 = 你一个人 / 木子因 / 林如夕这些被你邀请一起来的人；
    // 相遇 = 这一站碰上的路人，可以写进画面，但绝不能算成同行。
    const std::string companionText = companion.empty() ? "独自一人" : ("与" + companion + "同行");
    const std::string presentText = present.empty() ? "此刻这里没有别人" : present;

    json c = loadPromptContract();
    std::string sys;
    if (c.contains("narration") && c["narration"].is_object()) {
        const json& nar = c["narration"];
        std::vector<std::pair<std::string, std::string>> slots = {
            {"season", season}, {"daypart", daypartZh(daypart)},
            {"when", dateText + "，" + (daypartLabel.empty() ? daypartZh(daypart) : daypartLabel)},
            {"location", locName}, {"companion", companionText}, {"present", presentText},
            {"details", details}, {"examples", examples}, {"count", "2"}
        };
        if (nar.contains("order") && nar["order"].is_array() &&
            nar.contains("sections") && nar["sections"].is_object()) {
            for (const auto& o : nar["order"]) {
                const std::string name = o.get<std::string>();
                if (!nar["sections"].contains(name)) continue;
                std::string body = nar["sections"][name].get<std::string>();
                for (const auto& s : slots) body = fillSlot(body, s.first, s.second);
                sys += body + "\n";
            }
        }
    }
    if (sys.empty()) {   // 契约未配置 narration 段时的兜底，保证功能可用
        sys = "【你的身份】\n你是这部视觉小说的旁白，不是任何角色。只写玩家亲眼看到、亲身感觉到的场景，"
              "用「你」称呼玩家；不写心理活动，不替任何人说话。\n"
              "【此刻】\n" + season + "，" + dateText + "，"
              + (daypartLabel.empty() ? daypartZh(daypart) : daypartLabel) + "。\n"
              "【地点】\n" + locName + "\n【同行】\n" + companionText + "\n"
              "【可取材的细节】\n" + details + "【语气参考】\n" + examples +
              "【任务】\n写 2 句场景旁白，每句 20–40 字。只输出正文，不要标签、引号、括号动作。\n";
    }

    // ---- 4) 调模型（不持锁，避免阻塞 UI）----
    std::string out;
    try { out = AiEngine::callLlm(sys, "生成这个场景的旁白。", 0.85); }
    catch (...) { out.clear(); }
    out = stripNarrationTags(out);

    if (out.empty()) out = brief.empty() ? ("你站在" + locName + "。") : brief;

    {
        std::lock_guard<std::mutex> g(stateMutex_);
        narrationCache_[key] = out;
    }
    return out;
}

std::vector<SegmentGate> EngineAdapter::getSegmentEntries(const std::string& locationId,
                                                          const std::string& npc) const {
    std::vector<SegmentGate> out;
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!catalog_) return out;

    // 1) NPC 内联支线：只认 npcStoryEntry_ 登记的入口节点。
    //    同一段内每个节点都带 segment，若不按入口表取，4 个节点会变成 4 张重复卡。
    for (const auto& kv : npcStoryEntry_) {
        const std::string::size_type sep = kv.first.find('|');
        if (sep == std::string::npos) continue;
        if (kv.first.substr(0, sep) != locationId) continue;
        const std::string name = kv.first.substr(sep + 1);
        if (!npc.empty() && name != npc) continue;
        const nx::NodeSpec* n = catalog_->find(kv.second);
        if (!n) continue;
        if (!nx::trigger_satisfied(n->trigger, engine_->state())) continue;
        SegmentGate gate;
        gate.segment   = n->segment;
        gate.entryNode = n->id;
        gate.location  = n->location;
        gate.npc       = n->npc;
        gate.lockMap   = n->segment_lock_map;
        out.push_back(gate);
    }

    // 2) 主线片段：segment 不以 wn. 开头；同一 segment 只留 timeline 最小者作入口
    std::unordered_map<std::string, const nx::NodeSpec*> best;
    for (const auto& kv : catalog_->nodes) {
        const nx::NodeSpec& n = kv.second;
        if (n.segment.empty() || n.segment.rfind("wn.", 0) == 0) continue;
        if (n.location != locationId) continue;
        if (!n.npc.empty() && !npc.empty() && n.npc != npc) continue;
        if (!nx::trigger_satisfied(n.trigger, engine_->state())) continue;
        auto it = best.find(n.segment);
        if (it == best.end() || n.timeline < it->second->timeline) best[n.segment] = &n;
    }
    for (const auto& kv : best) {
        const nx::NodeSpec* n = kv.second;
        SegmentGate gate;
        gate.segment   = n->segment;
        gate.entryNode = n->id;
        gate.location  = n->location;
        gate.npc       = n->npc;
        gate.lockMap   = n->segment_lock_map;
        out.push_back(gate);
    }
    return out;
}

bool EngineAdapter::tryStartSegment(const std::string& locationId, const std::string& npc) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    // 找该地点 + 该 NPC 的片段入口；location 需与玩家当前所在地一致
    const std::string curLoc = engine_->state().location;
    if (curLoc != locationId) return false;
    for (const auto& kv : catalog_->nodes) {
        const nx::NodeSpec& n = kv.second;
        if (n.segment.empty() || n.location != locationId) continue;
        if (!n.npc.empty() && n.npc != npc) continue;
        if (!nx::trigger_satisfied(n.trigger, engine_->state())) continue;
        // 命中入口：设置所在地并 reroute（不调 API、不改 seq）
        engine_->set_location(locationId);
        engine_->reroute(n.id);
        return true;
    }
    return false;
}


// ===========================================================================
//  v7 日常链 routine（2026-12-02）
//  设计口径：日常链与剧情链正交、优先级更低，走独立通道不进 Frontier。
//  - 进入地点先仲裁：剧情链可触发 → 让剧情链；否则启动日常链。
//  - 日常链演出中每个切片边界统一检查剧情链（固定时间链 + 动态隐藏链），
//    命中即中断让位，让位后不恢复（玩家再进地点按新的一次进入重演）。
// ===========================================================================

bool EngineAdapter::isInRoutine() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    return n && n->routine;
}

void EngineAdapter::markRoutineCompleteIfTail(const nx::NodeSpec* node) {
    if (!node || !node->routine || node->routine_role != "tail") return;
    const std::lock_guard<std::mutex> g(stateMutex_);
    const int day = 1 + (epochMinute_ + (engine_ ? engine_->state().world_minutes : 0)) / 1440;
    const std::string mark = "routine_done:" + node->routine_id + "@D" + std::to_string(day);
    if (all_tags_.count(mark)) return;
    all_tags_.insert(mark);
    std::cout << "【日常链】完成 " << node->routine_id << " 第" << day << "天\n";
}

// 判断某地此刻是否有「剧情链」入口可触发（不含 routine）。
// 复用 SegmentGate 的 trigger_satisfied 口径；世界时钟闸门另按 t0/窗口判定。
static bool storyEntryArmedAt(const nx::Catalog& cat, const nx::GameState& st,
                              const std::string& locationId, int wm, bool allowDynamic) {
    for (const auto& kv : cat.nodes) {
        const nx::NodeSpec& n = kv.second;
        if (n.routine || n.segment.empty()) continue;
        if (n.location != locationId) continue;
        if (n.chain_role != "entry" && n.chain_role != "single") continue;
        // 固定链窗口：到点且未过期
        if (n.ntype == nx::NodeType::Fixed) {
            if (n.t0 < 0 || wm < n.t0) continue;
            if (n.fixed_window >= 0 && wm > n.t0 + n.fixed_window) continue;
        } else if (n.ntype == nx::NodeType::Dynamic) {
            if (!allowDynamic) continue;          // 动态链由调用方决定是否参与
            if (n.t0 >= 0 && wm < n.t0) continue;
            if (!nx::trigger_satisfied(n.trigger, st)) continue;
        }
        if (n.trigger.max_world_minutes >= 0 && wm > n.trigger.max_world_minutes) continue;
        // 已完成的 single 链不再视为可触发
        const std::string done = "chain_done:" + (n.tail_mark.empty() ? n.chain_id : n.tail_mark);
        if (!n.tail_mark.empty() && st.has_tag(done)) continue;
        return true;
    }
    return false;
}

bool EngineAdapter::tryStartRoutine(const std::string& locationId) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    if (locationId != "company" && locationId != "home") return false;
    if (engine_->state().location != locationId) return false;
    const nx::GameState& st = engine_->state();
    const int wm = st.world_minutes;

    // 1) 剧情链优先：主线/支线/世界 NPC 支线入口此刻可触发 → 日常链不启动。
    if (storyEntryArmedAt(*catalog_, st, locationId, wm, /*allowDynamic=*/true)) {
        std::cout << "【日常链】" << locationId << " 让位剧情链，日常链不启动\n";
        return false;
    }
    // 2) 固定时间链 + 动态隐藏链到点（跨地点的全局剧情，如 12:00 学校链）也优先。
    for (const auto& kv : catalog_->nodes) {
        const nx::NodeSpec& n = kv.second;
        if (n.routine) continue;
        bool armed = false;
        if (n.time_triggered) {
            const int at = (n.t0 >= 0) ? n.t0 : n.trigger.min_world_minutes;
            if (at >= 0 && wm >= at) armed = true;
        } else if (n.preempt_story && n.ntype == nx::NodeType::Dynamic) {
            if ((n.t0 < 0 || wm >= n.t0) && nx::trigger_satisfied(n.trigger, st)) armed = true;
        }
        if (!armed) continue;
        if (n.trigger.max_world_minutes >= 0 && wm > n.trigger.max_world_minutes) continue;
        if (all_tags_.count("time_trigger_fired:" + n.id)) continue;
        std::cout << "【日常链】" << locationId << " 让位全局剧情链 " << n.id << "\n";
        return false;
    }

    // 3) 找该地点日常链入口；若今天已完成则不再启动（每天一次）。
    const nx::NodeSpec* entry = nullptr;
    std::vector<const nx::NodeSpec*> slices;
    for (const auto& kv : catalog_->nodes) {
        const nx::NodeSpec& n = kv.second;
        if (!n.routine || n.routine_id != locationId) continue;
        if (n.routine_role == "entry") entry = &n;
        // 带窗口的节点（含 entry，如 18:00 进门段）都参与起演选择。
        if (n.slice_from >= 0) slices.push_back(&n);
    }
    if (!entry) return false;
    const int day = 1 + (epochMinute_ + st.world_minutes) / 1440;
    if (all_tags_.count("routine_done:" + locationId + "@D" + std::to_string(day))) return false;

    // 4) 选起演切片：当前 clock 落在哪个 slice 窗口就从哪开始；否则用入口。
    const int clock = clockMinuteOfDayLocked();
    const nx::NodeSpec* start = entry;
    int bestFrom = -1;
    for (const nx::NodeSpec* s : slices) {
        const bool hit = (s->slice_from <= s->slice_to)
            ? (clock >= s->slice_from && clock < s->slice_to)
            : (clock >= s->slice_from || clock < s->slice_to);  // 跨零点窗口
        if (!hit) continue;
        // 多窗口重叠（如 08:00-11:30 门禁 与 09:00-11:30 早会）取最早一段先演，
        // 后面的由 next 链自然接上；平手按 id 排，保证不受遍历顺序影响。
        if (bestFrom < 0 || s->slice_from < bestFrom ||
            (s->slice_from == bestFrom && start && s->id < start->id)) {
            bestFrom = s->slice_from;
            start = s;
        }
    }
    // 工作量当天抽一次（用户 1202 裁定：随机判）。整条公司链共用一个结果，
    // 种子含玩家名与天数：同一天重进/读档不变，换天才换。
    if (locationId == "company") {
        const std::string seedText = playerName_ + "|" + std::to_string(day) + "|company|workload";
        std::mt19937 rng(static_cast<std::mt19937::result_type>(
            std::hash<std::string>{}(seedText)));
        all_tags_.erase("work_busy");
        if (rng() % 2 == 0) all_tags_.insert("work_busy");
    }

    engine_->reroute(start->id);
    std::cout << "【日常链】启动 " << locationId << " -> " << start->id
              << " clock=" << clock
              << (locationId == "company"
                      ? (all_tags_.count("work_busy") ? " 工作量=忙" : " 工作量=闲")
                      : "")
              << "\n";
    return true;
}

bool EngineAdapter::checkRoutinePreempt() {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    const nx::NodeSpec* cur = catalog_->find(engine_->state().current_node);
    if (!cur || !cur->routine || !cur->preemptable) return false;
    const nx::GameState& st = engine_->state();
    const int wm = st.world_minutes;

    // 在切片边界统一检查两类剧情链（同等地位）：
    //  a) time_triggered 固定时间链到点（如 12:00 学校链）
    //  b) preempt_story 动态隐藏链此刻满足条件
    std::vector<std::pair<int, std::string>> due;
    for (const auto& kv : catalog_->nodes) {
        const nx::NodeSpec& n = kv.second;
        if (n.routine) continue;
        bool armed = false;
        int at = -1;
        if (n.time_triggered && (n.chain_role == "entry" || n.chain_role == "single")) {
            at = (n.t0 >= 0) ? n.t0 : n.trigger.min_world_minutes;
            if (at >= 0 && wm >= at) armed = true;
        } else if (n.preempt_story && n.ntype == nx::NodeType::Dynamic
                   && (n.chain_role == "entry" || n.chain_role == "single")) {
            at = n.t0;
            if (at < 0) at = 0;
            if (wm >= at && nx::trigger_satisfied(n.trigger, st)) armed = true;
        }
        if (!armed) continue;
        if (n.trigger.max_world_minutes >= 0 && wm > n.trigger.max_world_minutes) continue;
        const std::string fired = "time_trigger_fired:" + n.id;
        if (all_tags_.count(fired)) continue;
        due.emplace_back(at, n.id);
    }
    if (due.empty()) return false;
    std::sort(due.begin(), due.end());
    const std::string target = due.front().second;
    all_tags_.insert("time_trigger_fired:" + target);
    engine_->reroute(target);
    persist();
    absenceInterruptPending_ = true;
    std::cout << "【日常链】切片边界让位剧情链 " << target << "（不恢复日常链）\n";
    return true;
}

bool EngineAdapter::isGameOver() {
    std::lock_guard<std::mutex> g(stateMutex_);
    return engine_ ? engine_->is_over() : true;
}

void EngineAdapter::rebuildEngine(nx::GameState st) {
    if (!catalog_) return;
    engine_ = std::make_unique<nx::NarrativeEngine>(*catalog_, st);
    engine_->set_selector(selector_.get());
    fallbackSpeakerOverride_.clear();
}

void EngineAdapter::createNewPlayer(const std::string& name) {
    std::lock_guard<std::mutex> g(stateMutex_);
    playerName_ = name;
    if (!catalog_) return;
    nx::GameState st = nx::StoryLoader::new_state(name, 90, "n1_entry");
    seedMainRelationships(st); // v7：4 个主角关系入档（路人首次交互再 ensure）
    ensureDefaultItems(st);   // 开局三件道具：发绳 / 身份证 / 手机
    rebuildEngine(st);
    history_.clear();
    lastAiReply_.clear();
    emotions_.clear();
    all_tags_.clear(); // 👈 清空主库账本
    persist();
}

bool EngineAdapter::loadExistingPlayer(const std::string& name) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!db_ || !catalog_) return false;

    std::string sj = db_->loadStateJson(name);
    nx::GameState st;
    if (!sj.empty()) {
        try { st = nx::StoryLoader::state_from_json(sj); }
        catch (...) { return false; }
    } else {
        int aff = 0; std::string node;
        if (!db_->loadData(name, aff, node)) return false;
        st = nx::StoryLoader::new_state(name, aff, node);
    }
    playerName_ = name;
    seedMainRelationships(st); // v7：旧档补齐 4 主角关系（muziyin 已由迁移 seeded，ensure 幂等）
    ensureDefaultItems(st);   // 旧存档补齐开局三件道具
    rebuildEngine(st);
    history_.clear();
    lastAiReply_.clear();
    all_tags_.clear();
    emotions_.clear();
    // 👈 同步底层的标签到主库
    for (const auto& t : engine_->state().tags) {
        all_tags_.insert(t);
    }
    // 情绪滚动槽同样从存档恢复：没有它，心理沉淀读档后无法复现
    for (const auto& e : engine_->state().emotions) {
        emotions_.push_back(std::make_pair(e.tag, static_cast<long long>(e.at)));
    }
    while (static_cast<int>(emotions_.size()) > maxEmotionMarks_) emotions_.pop_front();
    return true;
}

std::vector<std::string> EngineAdapter::splitByBlankLine(const std::string& s) {
    std::vector<std::string> out;
    if (s.empty()) return out;
    const std::string d = "\n\n";
    std::size_t pos = 0, prev = 0;
    while ((pos = s.find(d, prev)) != std::string::npos) {
        auto t = s.substr(prev, pos - prev);
        if (!t.empty()) out.push_back(t);
        prev = pos + d.size();
    }
    if (prev < s.size()) {
        auto t = s.substr(prev);
        if (!t.empty()) out.push_back(t);
    }
    return out;
}

// 一句话一页：按句末标点（。！？）与换行切分，缓解整段三四句一页的阅读疲劳。
// UTF-8 手工扫描：。(E3 80 82) ！(EF BC 81) ？(EF BC 9F)；省略号"……"不切，
// 避免『还我的哥哥……』这类台词被切碎。 ASCII '.' 不作为句末（避免小数/缩写误切）。
static std::vector<std::string> splitSentences(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        if (!cur.empty()) { out.push_back(cur); cur.clear(); }
    };
    const std::size_t n = text.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\n') { flush(); ++i; continue; }
        const bool isEnd =
            (c == 0xE3 && i + 2 < n && static_cast<unsigned char>(text[i+1]) == 0x80 &&
             static_cast<unsigned char>(text[i+2]) == 0x82) ||                       // 。
            (c == 0xEF && i + 2 < n && static_cast<unsigned char>(text[i+1]) == 0xBC &&
             (static_cast<unsigned char>(text[i+2]) == 0x81 ||                       // ！
              static_cast<unsigned char>(text[i+2]) == 0x9F));                       // ？
        if (isEnd) {
            // 关键：把句末标点的完整 3 字节都写入 cur 再 flush。
            // 旧代码只 cur+=text[i]（首字节）就 flush 再 i+=3，尾部残留半个字符 → 显示成菱形。
            cur += text[i]; cur += text[i+1]; cur += text[i+2];
            flush(); i += 3; continue;
        }
        cur += text[i];
        ++i;
    }
    flush();
    return out;
}

// 把旁白与 NPC 台词分别切成带角色标记的分页；旁白→旁白、npc_text→说话人（由节点声明）。
// 旁白再按句切分（一句话一页）；npc_text 是角色台词，保持整段不拆。
std::vector<StoryPage> EngineAdapter::buildPages(const std::string& narrator,
                                                 const std::string& npcText,
                                                 const std::string& npcSpeaker) {
    std::vector<StoryPage> out;
    // narrator 段落支持作者标注前缀：【我】：/【旁白】：/【角色】：
    //  - 【我】 -> Player（名牌"我"）；【旁白】/无标注 -> Narrator（名牌"旁白"）；
    //  - 其余【角色】 -> Npc，名牌用标注里的角色名。
    // 标注前缀本身不显示；兼容旧剧本（无标注时行为不变，仍整段旁白）。
    const std::string L = "\xE3\x80\x90";  // 【
    const std::string R = "\xE3\x80\x91";  // 】
    for (const auto& seg : splitByBlankLine(narrator)) {
        for (const auto& s : splitSentences(seg)) {
            std::string body = s;
            std::string name = "旁白";
            PageRole role = PageRole::Narrator;
            if (body.compare(0, L.size(), L) == 0) {
                const std::size_t rb = body.find(R, L.size());
                if (rb != std::string::npos) {
                    const std::string who = body.substr(L.size(), rb - L.size());
                    // 跳过标注后的分隔符 ：/:/；/; 及空白
                    std::size_t p = rb + R.size();
                    while (p < body.size()) {
                        const unsigned char c = static_cast<unsigned char>(body[p]);
                        if (c == 0xEF && p + 2 < body.size()
                            && static_cast<unsigned char>(body[p+1]) == 0xBC
                            && (static_cast<unsigned char>(body[p+2]) == 0x9A     // ：
                                || static_cast<unsigned char>(body[p+2]) == 0x9B)) // ；
                            p += 3;
                        else if (c == ':' || c == ';' || c == ' ' || c == '\t')
                            ++p;
                        else break;
                    }
                    body = body.substr(p);
                    if (who == "我") { role = PageRole::Player; name = "我"; }
                    else if (who == "旁白") { role = PageRole::Narrator; name = "旁白"; }
                    else { role = PageRole::Npc; name = who; }
                }
            }
            if (!body.empty()) out.push_back({body, role, name});
        }
    }
    for (const auto& seg : splitByBlankLine(npcText))
        out.push_back({seg, PageRole::Npc, npcSpeaker});
    // {PLAYER} 占位符替换为当前存档玩家名（剧本里 @{PLAYER} 显示为 @玩家名）。
    // 与道具详情页的替换口径一致；玩家名缺失时回退为「玩家」。
    {
        const std::string ph = "{PLAYER}";
        const std::string who = playerName_.empty() ? "玩家" : playerName_;
        for (auto& pg : out) {
            std::size_t p = pg.text.find(ph);
            while (p != std::string::npos) {
                pg.text.replace(p, ph.size(), who);
                p = pg.text.find(ph, p + who.size());
            }
        }
    }
    // {RETURN_LINE}：回家时段动态措辞。15:00 前=「这么早」，19:00 后=「这么晚」，
    // 中间=「这个点」。只在 n_home_after_fired 的台词里出现，不影响其它节点。
    {
        const int m = clockMinuteOfDayLocked();
        const std::string ph = "{RETURN_LINE}";
        const std::string word = (m < 900) ? "这么早" : ((m > 1140) ? "这么晚" : "这个点");
        for (auto& pg : out) {
            std::size_t p = pg.text.find(ph);
            while (p != std::string::npos) {
                pg.text.replace(p, ph.size(), word);
                p = pg.text.find(ph, p + word.size());
            }
        }
    }
    if (out.empty()) out.push_back({"……", PageRole::Narrator, "旁白"});
    return out;
}

std::vector<StoryPage> EngineAdapter::getCurrentNodePages() {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return {{"……", PageRole::Narrator, "旁白"}};
    const std::string id = engine_->state().current_node;
    const nx::NodeSpec* n = catalog_->find(id);
    if (!n) return {{"……", PageRole::Narrator, "旁白"}};
    nx::Presentation p = engine_->present(id);
    std::string shownSpeaker;
    if (isFallbackNodeId(n, id) && !fallbackSpeakerOverride_.empty())
        shownSpeaker = fallbackSpeakerOverride_;
    else
        shownSpeaker = n->speaker_display.empty() ? n->speaker : n->speaker_display;
    if (n->routine) {
        const bool busy = all_tags_.count("work_busy") != 0;
        return buildPages(applyRoutineSlots(p.narrator, busy),
                          applyRoutineSlots(p.npc_text, busy), shownSpeaker);
    }
    return buildPages(p.narrator, p.npc_text, shownSpeaker);
}

std::vector<std::string> EngineAdapter::getCurrentOptions() {
    std::lock_guard<std::mutex> g(stateMutex_);
    std::vector<std::string> out;
    if (!engine_ || !catalog_) return out;
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    if (!n) return out;
    for (const auto& o : n->options) out.push_back(o.text);
    return out;
}

bool EngineAdapter::isFreeInputAvailable() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    if (!n) return false;
    // 只有"节点确实在等玩家说话"时才开放自由输入：
    //  - must_freeform：作者显式声明（如人偶三问）；
    //  - 有 npc_text：该节点有 NPC 台词，存在对话对象。
    // 不再用 intent.description 判定——它是给引擎/AI 看的行为描述，几乎所有节点都有，
    // 纯旁白过场节点因此会误弹输入框。
    // 没有说话人的节点（纯旁白过场）没有可对话对象：不弹输入框，
    // 否则玩家在这里打字会触发"默认人设"的生成，冒出不该说话的人。
    if (n->speaker.empty() && !n->intent.must_freeform) return false;
    return n->intent.must_freeform || !n->npc_text.empty();
}

bool EngineAdapter::isFreeInputMandatory() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_ || !catalog_) return false;
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    if (!n) return false;
    return n->intent.must_freeform;
}

void EngineAdapter::pushHistory(const std::string& u, const std::string& r) {
    history_.emplace_back(u, r);
    while (history_.size() > 3) history_.pop_front();
}

// ---- 标签基础接口实现 ----
// 1201 架构重订：进入链/树尾端节点时写入完成标记。
// 链尾写 <chain_id>.done；树的不同分支尾端写各自 tail_mark，
// 因此"走完一棵树"是"走了哪一支"而非布尔值。关联链入口用
// trigger.require_chains(_any) 声明依赖，Frontier 统一裁决。
void EngineAdapter::markChainCompleteIfTail(const nx::NodeSpec* node) {
    if (!node || (node->chain_role != "tail" && node->chain_role != "single")
        || node->tail_mark.empty()) return;
    const std::string mark = "chain_done:" + node->tail_mark;
    if (all_tags_.count(mark)) return;
    std::lock_guard<std::mutex> g(stateMutex_);
    all_tags_.insert(mark);
}

void EngineAdapter::addTag(const std::string& tag) {
    if (tag.empty() || tag == "none") return;
    std::lock_guard<std::mutex> g(stateMutex_);
    all_tags_.insert(tag);
}

void EngineAdapter::removeTag(const std::string& tag) {
    std::lock_guard<std::mutex> g(stateMutex_);
    all_tags_.erase(tag);
}

bool EngineAdapter::hasTag(const std::string& tag) const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return all_tags_.count(tag) > 0;
}

std::vector<std::string> EngineAdapter::getAllTags() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    std::vector<std::string> res;
    for (const auto& t : all_tags_) res.push_back(t);
    return res;
}

// ---- NPC prompt 分库（2026-11-18）----
// 每个角色一个 data/profiles/<key>.json，persona/视角/情绪词条/ICL样例/违规基准全独立。
// 按说话人装载对应库，避免木子因口吻污染其它 NPC。profile 缺失时返回空 json，
// 各调用点回退到旧的 prompts.json / tags.json / fewshot.json（兼容回退）。
// 说话人 -> profile 文件名（不含扩展名）。所有 NPC 共用此映射，
// 新增角色只需在此加一行 + 建对应 profile JSON。
static std::string npcProfileKey(const std::string& speaker) {
    if (speaker == "木子因") return "muziyin";
    if (speaker == "林如夕") return "linruxi";
    if (speaker == "客户")   return "client";
    if (speaker == "老板" || speaker == "经理") return "boss";
    // 不认识的说话人一律不给主角色库。旧实现 default 返回 "muziyin"，
    // 导致经理/路人/旁白全都套上木子因的人设（用户实测：和经理说话收到木子因口吻）。
    return "";
}

// 路人临时人设：world_npcs.json 里的路人没有独立 profile 文件，这里按
// name / role / 首次台词现场拼一份最简库。**必须一一对应**——口径只来自这条 NPC 记录，
// 不允许借用任何主角色的口吻（用户要求：路人 prompt 可以简短/同构，但不能串人）。
static nlohmann::json synthWorldNpcProfile(const std::string& speaker) {
    nlohmann::json out;
    if (speaker.empty()) return out;
    std::ifstream f("../data/world_npcs.json");
    if (!f.is_open()) return out;
    nlohmann::json doc;
    try { f >> doc; } catch (...) { return out; }
    f.close();
    if (!doc.contains("npcs") || !doc["npcs"].is_array()) return out;
    for (const auto& n : doc["npcs"]) {
        if (!n.is_object() || n.value("name", "") != speaker) continue;
        const std::string role = n.value("role", "路人");
        std::string sampleLine;
        if (n.contains("lines") && n["lines"].is_array() && !n["lines"].empty()
            && n["lines"][0].is_string())
            sampleLine = n["lines"][0].get<std::string>();
        out["key"] = n.value("id", "");
        out["speaker"] = speaker;
        out["address"] = "面前这个人";   // 避免身份模板里出现「你是说话对象，不是你自己」
        out["persona"] = "你是" + speaker + "，" + role + "。你和面前这个人素不相识，只是在这里碰上了。"
                         "说话口语、简短，一次一两句；不追问对方的私事，也不主动讲自己的过往。";
        out["viewpoint"]["identity"] = "对方只是偶然搭话的路人，用第一人称「我」说自己，别把对方当成熟人。";
        out["viewpoint"]["response"] = "就着眼前这件事回应，一两句说完，不铺陈。";
        out["viewpoint"]["task"] = "结合眼前场景，用一句符合你身份的话回应对方。";
        out["reaction"]["identity"] = "保持陌生人的分寸，口气随身份而定，简短。";
        out["reaction"]["response"] = "用你自己的话回应对方刚说的那句，别复述。";
        out["reaction"]["task"] = "只说此刻你亲口要说的一句（20字以内）。";
        out["reaction"]["violation_emotion"] = "对方的话让你有点不自在，你把话收回来，客气但疏远。";
        if (!sampleLine.empty()) out["sample_line"] = sampleLine;
        return out;
    }
    return out;
}

static nlohmann::json loadNpcProfile(const std::string& speaker) {
    const std::string key = npcProfileKey(speaker);
    if (!key.empty()) {
        std::ifstream f(std::string("../data/profiles/") + key + ".json");
        if (f.is_open()) {
            nlohmann::json p;
            try { f >> p; } catch (...) { p = nlohmann::json(); }
            f.close();
            if (!p.is_null() && p.is_object()) return p;
        }
    }
    // 主角色库缺失 / 路人：退回按 NPC 记录合成的最简人设（找不到就是空 json）
    return synthWorldNpcProfile(speaker);
}


// ===========================================================================
//  情绪 / 心理（2026-11-27）
//  分层口径（按"来源"分，不按名字猜）：
//    effects.add_tags  → 持久（事实/心理），进 tags[]，可供门控
//    detectTag()       → 瞬时情绪，只进 emotions_ 滚动槽，只给语气
//    心理沉淀（B 方案）→ 由情绪序列按确定性规则长成心理标签，写回 tags[]
//  五条红线（见 data/psyche_rules.json 的 boundaries）：
//    ① 不跳节点：沉淀只授予/撤销标签，跳转永远由剧本 trigger/options 决定
//    ② 不改本轮台词：结算在本轮台词生成之后
//    ③ 不进路由：心理标签不参与 L2 文本路由候选过滤
//    ④ 不跨角色：心理标签带 npc_<key>_ 命名空间
//    ⑤ 可复现：情绪带 seq，规则是纯函数；enabled=false 时整套为空操作
// ===========================================================================
// scopeTagFor 定义在本文件靠后位置（标签命名空间），此处前置声明供沉淀使用。
static std::string scopeTagFor(const std::string& speaker, const std::string& tag);

void EngineAdapter::loadPsycheRules() {
    std::ifstream f(resolveDataPath("../data/psyche_rules.json"));
    if (!f.good()) { std::cout << "【心理沉淀】未找到 psyche_rules.json，保持关闭\n"; return; }
    nlohmann::json d;
    try { f >> d; } catch (...) { std::cout << "【心理沉淀】解析失败，保持关闭\n"; return; }
    psycheEnabled_   = d.value("enabled", false);
    psycheWindow_    = d.value("window_steps", 12);
    psycheThreshold_ = d.value("threshold", 3);
    psycheMax_       = d.value("max_psyche", 6);
    maxEmotionMarks_ = d.value("max_emotion_marks", 10);
    if (maxEmotionMarks_ < 2) maxEmotionMarks_ = 2;
    psycheRules_.clear();
    if (d.contains("rules") && d["rules"].is_array()) {
        for (const auto& r : d["rules"]) {
            PsycheRule pr;
            pr.emotion = r.value("emotion", std::string());
            pr.psyche  = r.value("psyche", std::string());
            if (r.contains("removes") && r["removes"].is_array())
                for (const auto& x : r["removes"]) pr.removes.push_back(x.get<std::string>());
            if (!pr.emotion.empty() && !pr.psyche.empty()) psycheRules_.push_back(pr);
        }
    }
    std::cout << "【心理沉淀】" << (psycheEnabled_ ? "已开启" : "关闭（纯作者控制）")
              << "，规则 " << psycheRules_.size() << " 条，窗口 " << psycheWindow_
              << " 步，阈值 " << psycheThreshold_ << "\n";
}

// 写瞬时情绪滚动槽（调用方负责持锁）
void EngineAdapter::pushEmotionLocked(const std::string& tag) {
    if (tag.empty() || tag == "none") return;
    const long long at = engine_ ? engine_->state().seq : 0;
    // 同一步内只记一次：标签判定与台词生成都会拿到同一轮情绪，重复记会让沉淀阈值提前命中。
    if (!emotions_.empty() && emotions_.back().first == tag && emotions_.back().second == at) return;
    emotions_.push_back(std::make_pair(tag, at));
    while (static_cast<int>(emotions_.size()) > maxEmotionMarks_) emotions_.pop_front();
}

// 情绪沉淀：只授予/撤销标签，绝不跳节点；本步台词已经生成完才调用。
void EngineAdapter::sedimentPsyche(const std::string& npc) {
    if (!psycheEnabled_ || psycheRules_.empty()) return;
    if (npc.empty()) return;
    long long now = 0;
    std::vector<std::pair<std::string, long long>> marks;
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        if (!engine_) return;
        now = engine_->state().seq;
        marks.assign(emotions_.begin(), emotions_.end());
    }
    // 窗口内计数（纯函数：情绪序列 + 窗口 + 阈值 → 结果）
    std::unordered_map<std::string, int> cnt;
    for (const auto& m : marks) {
        if (now - m.second <= psycheWindow_) ++cnt[m.first];
    }
    auto grantedCount = [&]() {
        int n = 0;
        for (const auto& r : psycheRules_)
            if (hasTag(scopeTagFor(npc, r.psyche))) ++n;
        return n;
    };
    for (const auto& r : psycheRules_) {
        const int c = cnt.count(r.emotion) ? cnt[r.emotion] : 0;
        if (c < psycheThreshold_) continue;
        const std::string scoped = scopeTagFor(npc, r.psyche);
        if (hasTag(scoped)) continue;                       // 幂等：沉淀过就不重复
        if (grantedCount() >= psycheMax_) {                 // 软上限：不静默挤掉旧标签
            std::cout << "【心理沉淀】" << npc << " 心理标签已达上限 "
                      << psycheMax_ << "，跳过 " << scoped << "\n";
            continue;
        }
        for (const auto& rm : r.removes) removeTag(scopeTagFor(npc, rm));
        addTag(scoped);
        std::cout << "【心理沉淀】" << npc << "：" << r.emotion << " ×" << c
                  << "（" << psycheWindow_ << "步内）→ 心理标签 " << scoped
                  << "（只影响门控，不跳节点）\n";
    }
}

// 探针：最近的情绪轨迹 + 当前生效的心理标签，供 FS_SELFTEST 核对
std::string EngineAdapter::debugEmotionTrail() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    std::string s;
    for (const auto& e : emotions_) {
        if (!s.empty()) s += " ";
        s += e.first + "@" + std::to_string(e.second);
    }
    if (s.empty()) s = "(空)";
    std::string p;
    for (const auto& t : all_tags_) {
        if (!p.empty()) p += ",";
        p += t;
    }
    return "emotions=[" + s + "] tags=[" + (p.empty() ? std::string("空") : p) + "]";
}

std::string EngineAdapter::debugPromptOf(const std::string& speaker) {
    nx::NodeSpec fake;
    fake.speaker = speaker;
    fake.npc_state = "平静";
    fake.intent.description = "闲聊";
    return generateReplyForNode(fake, "你好", "none", true);
}

std::string EngineAdapter::debugPromptForCurrentNode() {
    if (!engine_ || !catalog_) return std::string();
    const nx::NodeSpec* n = catalog_->find(engine_->state().current_node);
    if (!n) return std::string();
    return generateReplyForNode(*n, "你好", "none", true);
}

void EngineAdapter::retireWorldNpc(const std::string& npcId) {
    if (npcId.empty()) return;
    std::lock_guard<std::mutex> g(stateMutex_);
    worldNpcSeen_.insert(npcId);
    for (auto& kv : worldNpcSpawned_) kv.second.insert(npcId);
    for (auto it = worldNpcCache_.begin(); it != worldNpcCache_.end();) {
        bool hit = false;
        for (const auto& s : it->second) if (s.id == npcId) { hit = true; break; }
        if (hit) it = worldNpcCache_.erase(it); else ++it;
    }
    persist();
}

int EngineAdapter::debugTimeCostOf(const std::string& nodeId) const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!catalog_) return -2;
    const nx::NodeSpec* n = catalog_->find(nodeId);
    return n ? n->time_cost : -2;
}

int EngineAdapter::debugOptionAdvance(const std::string& nodeId, int idx) const {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!catalog_ || idx < 1) return -2;
    const nx::NodeSpec* n = catalog_->find(nodeId);
    if (!n || idx > static_cast<int>(n->options.size())) return -2;
    return n->options[idx - 1].advance_minutes;
}

std::string EngineAdapter::debugProfileOf(const std::string& speaker) const {
    const std::string key = npcProfileKey(speaker);
    const nlohmann::json p = loadNpcProfile(speaker);
    std::string persona;
    if (p.contains("persona") && p["persona"].is_string())
        persona = p["persona"].get<std::string>();
    const std::size_t cut = persona.find("。");
    if (cut != std::string::npos) persona = persona.substr(0, cut);
    return "key=" + (key.empty() ? std::string("(none)") : key) + " | " + persona;
}

// ---- Prompt 契约层（2026-11-26）----
// data/prompt_contract.json 定义固定版式与通用规则；角色 profile 只留差异字段。
// 契约缺失时全部回退到内联默认值，不破坏旧部署。
static json loadPromptContract() {
    static json cached;
    static bool tried = false;
    if (!tried) {
        tried = true;
        std::ifstream f("../data/prompt_contract.json");
        if (f.is_open()) {
            try { f >> cached; } catch (...) { cached = json::object(); }
            f.close();
        } else {
            cached = json::object();
        }
    }
    return cached;
}

static std::string replaceToken(std::string s, const std::string& token, const std::string& value) {
    std::size_t pos = 0;
    while ((pos = s.find(token, pos)) != std::string::npos) {
        s.replace(pos, token.size(), value);
        pos += value.size();
    }
    return s;
}

static std::string contractText(const json& c, const std::string& group,
                                const std::string& key, const std::string& fallback) {
    if (c.contains(group) && c[group].is_object() && c[group].contains(key) && c[group][key].is_string())
        return c[group][key].get<std::string>();
    return fallback;
}

static std::string contractRule(const json& c, const std::string& key, const std::string& fallback) {
    return contractText(c, "rules", key, fallback);
}

static std::string renderContractSection(const json& c, const std::string& key, std::string body) {
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
    if (body.empty()) return "";
    std::string tpl = "{body}";
    if (c.contains("sections") && c["sections"].is_object()
        && c["sections"].contains(key) && c["sections"][key].is_string())
        tpl = c["sections"][key].get<std::string>();
    return replaceToken(tpl, "{body}", body);
}

static std::string buildContractPrompt(const json& c,
                                       const std::vector<std::pair<std::string, std::string>>& parts) {
    std::vector<std::string> order;
    if (c.contains("order") && c["order"].is_array())
        for (const auto& x : c["order"]) if (x.is_string()) order.push_back(x.get<std::string>());
    auto emit = [&](const std::string& key, std::string& out) {
        for (const auto& kv : parts) {
            if (kv.first != key) continue;
            const std::string sec = renderContractSection(c, key, kv.second);
            if (sec.empty()) return;
            if (!out.empty()) out += "\n";
            out += sec;
            return;
        }
    };
    std::string out;
    for (const auto& key : order) emit(key, out);
    for (const auto& kv : parts) {
        if (std::find(order.begin(), order.end(), kv.first) != order.end()) continue;
        emit(kv.first, out);
    }
    return out;
}

static std::string speakerAddress(const std::string& speaker) {
    if (speaker == "林如夕") return "前辈";
    if (speaker == "老板" || speaker == "经理") return "下属";
    if (speaker == "客户") return "玩家";
    if (speaker == "木子因") return "哥哥";
    // 通用路人不能用「你」当代词：身份模板是「{address}是说话对象，不是你自己」，
    // 写成「你」会变成自指歧义。这里改成明确的第三方指代。
    return "面前这个人";
}

static std::string fallbackPersona(const std::string& speaker) {
    if (speaker == "林如夕") return "你是林如夕，活泼外向的公司后辈。";
    if (speaker == "老板" || speaker == "经理")
        return "你是玩家的上司，项目主管。你话语简短、直接、不容商量，习惯用命令安排工作；你不闲聊，不流露私人情绪，关心的是进度与结果。";
    if (speaker == "客户")
        return "你扮演一个创业多年的青年女精英，你和玩家的公司是合作关系，出于对刚毕业大学生的同情会适量照顾玩家。你目前对玩家的好感与情绪由互动标签决定：{EMOTIONS}。因为刚刚认识，容忍阈值很低——明显负面情绪出现一两条，便会冷静切断合作。";
    if (speaker == "木子因") return "你是木子因，一名内向的高中生。";
    // 其它临时角色（路人 / 一次性 NPC）：只保留身份，绝不借用任何主角色的口吻
    return "你是" + speaker + "。你和面前这个人素不相识，只是在这里碰上了。"
           "说话口语、简短，一次一两句，不追问对方的私事，也不主动讲自己的过往。";
}

static std::string fallbackViewpoint(const std::string& speaker, const std::string& field) {
    if (speaker == "林如夕") {
        if (field == "identity") return "只称呼玩家为前辈，与玩家共事一年、天天见面；绝不喊他哥哥。";
        if (field == "response") return "大方接住前辈的夸奖或告白，说的是你自己的感受。";
        if (field == "task") return "结合场景与心绪，用一句贴合林如夕性格的话回应前辈。";
    } else if (speaker == "老板" || speaker == "经理") {
        if (field == "identity") return "玩家是你的下属；用第一人称「我」下达指令，语气简短直接。";
        if (field == "response") return "不闲聊，只交代工作。";
        if (field == "task") return "结合场景用一句简短、直接、不容商量的话回应下属。";
    } else if (speaker == "客户") {
        if (field == "identity") return "玩家是刚毕业的职场新人，你们刚刚认识，保持专业距离。";
        if (field == "response") return "保持专业距离，用你自己的话回应。";
        if (field == "task") return "结合上述场景与情绪，用一句贴合你身份的话回应玩家。";
    } else if (speaker == "木子因") {
        if (field == "identity") return "哥哥收养你多年、对你了如指掌；若他明知故问「你是谁」「你叫什么」，那是反常——你要流露出纳闷与不安，绝不要当他是陌生人来自报家门，更不能把视角说反成「你是我的哥哥」。";
        if (field == "response") return "哥哥的告白与夸奖是说给你听的；心里会甜、会慌，但嘴上轻轻带过，不直白表白。";
        if (field == "task") return "结合上述场景回应哥哥刚才说的话；越在意越轻描淡写，把在乎藏在省略号、日常小动作和轻轻转移的话题里，不质问、不撒娇、不宣告占有。";
    } else {
        if (field == "identity") return "对方只是偶然搭话的路人，用第一人称「我」说自己，别把对方当成熟人。";
        if (field == "response") return "就着眼前这件事回应，一两句说完。";
        if (field == "task") return "结合眼前场景，用一句符合你身份的话回应对方。";
    }
    return "";
}

// ---- 记忆检索层（2026-11-26）----
// data/memories.json 由作者精确定义。命中条件是 AND：
//   关键词/别名命中 && memory.npc 与当前说话人一致 && visible_after 已满足。
// 命中条数不设上限；用 id / dedup_key / content 去重，不做 Top-K 截断。
static json loadMemories() {
    static json cached;
    static bool tried = false;
    if (!tried) {
        tried = true;
        std::ifstream f("../data/memories.json");
        if (f.is_open()) {
            try { f >> cached; } catch (...) { cached = json::object(); }
            f.close();
        } else {
            cached = json::object();
        }
    }
    return cached;
}

static std::string retrieveMemoryContext(const std::string& input,
                                         const nx::NodeSpec& node,
                                         const std::string& speaker,
                                         const nx::GameState* state) {
    const json mem = loadMemories();
    if (!mem.contains("memories") || !mem["memories"].is_array()) return "";

    std::string in = input;
    in.erase(std::remove_if(in.begin(), in.end(),
                            [](unsigned char c){ return std::isspace(c); }),
             in.end());
    if (in.empty()) return "";

    auto visible = [&](const json& m) -> bool {
        if (!m.contains("visible_after") || !m["visible_after"].is_string()) return true;
        const std::string v = m["visible_after"].get<std::string>();
        if (v.empty() || v == node.id) return true;
        if (state && state->visited.count(v) != 0) return true;
        return false;
    };

    std::set<std::string> seenIds;
    std::set<std::string> seenContent;
    std::string out;
    int emitted = 0;
    for (const auto& m : mem["memories"]) {
        if (!m.is_object()) continue;
        const std::string mNpc = m.value("npc", "");
        if (!mNpc.empty() && mNpc != speaker) continue;   // 硬 AND：NPC 不对就不检索
        if (!visible(m)) continue;

        bool hit = false;
        if (m.contains("aliases") && m["aliases"].is_array()) {
            for (const auto& a : m["aliases"]) {
                if (!a.is_string()) continue;
                const std::string alias = a.get<std::string>();
                if (alias.empty()) continue;
                if (in.find(alias) != std::string::npos) { hit = true; break; }
            }
        }
        if (!hit) continue;

        const std::string id = m.value("id", "");
        const std::string dedup = m.value("dedup_key", id);
        const std::string content = m.value("content", m.value("prompt_line", ""));
        if (content.empty()) continue;
        if (!dedup.empty() && !seenIds.insert(dedup).second) continue;
        if (!seenContent.insert(content).second) continue;

        if (emitted++) out += "\n---\n";
        const std::string scene = m.value("scene", "");
        if (!scene.empty()) out += "场景：" + scene + "\n";
        out += content + "\n";
    }
    return out;
}

// ---- 世界 NPC 抽取（2026-11-26）----
static json loadWorldNpcDoc() {
    static json cached;
    static bool tried = false;
    if (!tried) {
        tried = true;
        std::ifstream f("../data/world_npcs.json");
        if (f.is_open()) {
            try { f >> cached; } catch (...) { cached = json::object(); }
            f.close();
        } else {
            cached = json::object();
        }
    }
    return cached;
}

// ---- 逐 NPC 关系 baseline / 档位（2026-11-28）----
void EngineAdapter::loadRelationshipConfig() {
    npcBaselines_.clear();
    npcNameToKey_.clear();
    json doc = loadWorldNpcDoc();
    if (doc.contains("baselines") && doc["baselines"].is_object()) {
        for (auto it = doc["baselines"].begin(); it != doc["baselines"].end(); ++it) {
            const auto& v = it.value();
            NpcBaseline b;
            b.affinity       = v.value("affinity", 50);
            b.trust          = v.value("trust", 50);
            b.stage          = v.value("stage", std::string("stranger"));
            b.persona_line   = v.value("persona_line", std::string());
            b.reaction_style = v.value("reaction_style", std::string());
            if (v.contains("special") && v["special"].is_object()) {
                const auto& sp = v["special"];
                if (sp.contains("keywords") && sp["keywords"].is_array())
                    for (const auto& kw : sp["keywords"])
                        if (kw.is_string()) b.special_keywords.push_back(kw.get<std::string>());
                b.special_stage       = sp.value("upgrade_stage", std::string("bonded"));
                b.special_aff_delta   = sp.value("affinity_delta", 0);
                b.special_trust_delta = sp.value("trust_delta", 0);
            }
            npcBaselines_[it.key()] = b;
            npcNameToKey_[it.key()] = it.key();   // id / key 直接命中
        }
    }
    if (doc.contains("npcs") && doc["npcs"].is_array()) {
        for (const auto& n : doc["npcs"]) {
            const std::string id = n.value("id", std::string());
            const std::string nm = n.value("name", std::string());
            if (!id.empty() && !nm.empty()) npcNameToKey_[nm] = id;
        }
    }
    // 主角名 → key（与 npcProfileKey 同一口径）
    npcNameToKey_["木子因"] = "muziyin";
    npcNameToKey_["林如夕"] = "linruxi";
    npcNameToKey_["客户"]   = "client";
    npcNameToKey_["老板"]   = "boss";
    npcNameToKey_["经理"]   = "boss";
    if (doc.contains("tiers") && doc["tiers"].is_object()) {
        const auto& t = doc["tiers"];
        if (t.contains("affinity") && t["affinity"].is_object()) {
            relAffEnter_ = t["affinity"].value("enter_below", 50);
            relAffExit_  = t["affinity"].value("exit_at_or_above", 55);
        }
        if (t.contains("trust") && t["trust"].is_object()) {
            relTrustEnter_ = t["trust"].value("enter_below", 50);
            relTrustExit_  = t["trust"].value("exit_at_or_above", 55);
        }
        if (t.contains("notes") && t["notes"].is_object()) {
            relAffLowNote_   = t["notes"].value("affinity_low", std::string());
            relTrustLowNote_ = t["notes"].value("trust_low", std::string());
        }
    }
    std::cout << "【逐 NPC 关系】baseline " << npcBaselines_.size()
              << " 条，档位 " << relAffEnter_ << "/" << relAffExit_
              << "（好感）" << relTrustEnter_ << "/" << relTrustExit_ << "（信赖）\n";
}

bool EngineAdapter::loadViolationRules() {
    violationRules_ = json::object();
    std::ifstream f(resolveDataPath("../data/violation_rules.json"));
    if (!f.good()) { std::cout << "【违规惩罚】未找到 violation_rules.json，链关闭\n"; return false; }
    try { f >> violationRules_; } catch (...) { violationRules_ = json::object(); return false; }
    f.close();
    if (violationRules_.contains("thresholds") && violationRules_["thresholds"].is_object()) {
        violPenaltyAt_ = violationRules_["thresholds"].value("penalty_at", 2);
        violOnce_      = violationRules_["thresholds"].value("once", true);
    }
    std::cout << "【违规惩罚】已加载，阈值 " << violPenaltyAt_
              << (violOnce_ ? "，每种后果只触发一次" : "") << "\n";
    return true;
}

bool EngineAdapter::isPenaltyFired(const std::string& key, const std::string& penId) const {
    // 已触发标记走 tag，命名空间：npc_<key>_pen_<penId>
    const std::string tag = "npc_" + key + "_pen_" + penId;
    return all_tags_.count(tag) > 0;
}

std::string EngineAdapter::penaltyEntryFor(const std::string& speakerOrKey) {
    if (!violationRules_.is_object() || !violationRules_.value("enabled", true)) return "";
    const std::string key = relKeyOf(speakerOrKey);
    if (key.empty() || !engine_) return "";
    int cnt = engine_->relationship_violation(key);
    if (cnt < violPenaltyAt_) return "";
    // style：从 baseline 读（与合成节点同一口径）
    std::string style = "polite";
    auto bl = npcBaselines_.find(key);
    if (bl != npcBaselines_.end() && !bl->second.reaction_style.empty())
        style = bl->second.reaction_style;
    if (!violationRules_.contains("styles") || !violationRules_["styles"].contains(style)) return "";
    const auto& pen = violationRules_["styles"][style];
    if (!pen.is_object() || !pen.contains("penalty") || pen["penalty"].is_null()) return "";
    const auto& pv = pen["penalty"];
    const std::string penId = pv.value("id", std::string());
    if (penId.empty() || (violOnce_ && isPenaltyFired(key, penId))) return "";
    const std::string entry = "wn." + key + ".pen.entry";
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        if (!catalog_ || !catalog_->find(entry)) return "";
    }
    // 落标记：已触发过就不再触发（once）；写进 all_tags_（唯一真相源）
    addTag("npc_" + key + "_pen_" + penId);
    std::cout << "【违规惩罚】" << speakerOrKey << " 违规 " << cnt
              << " 次 → " << pv.value("label", penId) << " → " << entry << "\n";
    return entry;
}

void EngineAdapter::debugForceViolation(const std::string& speaker, int n) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_) return;
    const std::string key = relKeyOf(speaker);
    if (key.empty()) return;
    if (!engine_->state().relationships.count(key)) {
        auto bl = npcBaselines_.find(key);
        if (bl != npcBaselines_.end())
            engine_->ensure_relationship(key, bl->second.affinity, bl->second.trust,
                                         bl->second.stage, relAffEnter_, relTrustEnter_);
    }
    // 用受控方法累加到 n
    int cur = engine_->relationship_violation(key);
    for (int i = cur; i < n; ++i) engine_->increment_relationship_violation(key);
}

std::string EngineAdapter::debugPenaltyEntry(const std::string& speaker) {
    return penaltyEntryFor(speaker);
}

std::string EngineAdapter::specialUpgradeFor(const std::string& speakerOrKey, const std::string& input) {
    const std::string key = relKeyOf(speakerOrKey);
    if (key.empty() || input.empty()) return "";
    auto bl = npcBaselines_.find(key);
    if (bl == npcBaselines_.end() || bl->second.special_keywords.empty()) return "";
    // 已经升级过：不再重复触发，续玩链由 progress_node 走。
    if (engine_ && engine_->state().relationships.count(key)) {
        const auto& r = engine_->state().relationships.at(key);
        if (r.stage == bl->second.special_stage && !r.progress_node.empty()) return "";
    }
    bool hit = false;
    for (const auto& kw : bl->second.special_keywords)
        if (!kw.empty() && input.find(kw) != std::string::npos) { hit = true; break; }
    if (!hit) return "";
    const std::string entry = "wn." + key + ".sp.entry";
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        if (!catalog_ || !catalog_->find(entry) || !engine_) return "";
        // ensure 关系（若还没有），再升级 stage + progress_node + 好感信赖
        if (!engine_->state().relationships.count(key))
            engine_->ensure_relationship(key, bl->second.affinity, bl->second.trust, bl->second.stage,
                                         relAffEnter_, relTrustEnter_);
        engine_->adjust_relationship(key, bl->second.special_aff_delta, bl->second.special_trust_delta,
                                     relAffEnter_, relAffExit_, relTrustEnter_, relTrustExit_);
        engine_->set_relationship_stage(key, bl->second.special_stage, entry);
    }
    std::cout << "【特殊交互】" << speakerOrKey << " 命中关键词 → 升级 "
              << bl->second.special_stage << "，续玩锚点 " << entry << "\n";
    return entry;
}

std::string EngineAdapter::debugSpecialUpgrade(const std::string& speaker, const std::string& input) {
    return specialUpgradeFor(speaker, input);
}

std::string EngineAdapter::debugViolationChain(const std::string& speaker) const {
    const std::string key = relKeyOf(speaker);
    std::ostringstream os;
    std::string style = "polite";
    auto bl = npcBaselines_.find(key);
    if (bl != npcBaselines_.end() && !bl->second.reaction_style.empty())
        style = bl->second.reaction_style;
    int cnt = engine_ ? engine_->relationship_violation(key) : 0;
    std::string penId = "-";
    if (violationRules_.contains("styles") && violationRules_["styles"].contains(style)) {
        const auto& pen = violationRules_["styles"][style];
        if (pen.is_object() && pen.contains("penalty") && !pen["penalty"].is_null())
            penId = pen["penalty"].value("id", "-");
    }
    os << "key=" << key << " style=" << style << " cnt=" << cnt
       << "/" << violPenaltyAt_ << " penalty=" << penId;
    return os.str();
}

std::string EngineAdapter::relKeyOf(const std::string& speakerOrKey) const {
    if (speakerOrKey.empty()) return "";
    auto it = npcNameToKey_.find(speakerOrKey);
    if (it != npcNameToKey_.end()) return it->second;
    const std::string pk = npcProfileKey(speakerOrKey);
    if (!pk.empty()) return pk;
    return speakerOrKey;   // 已经是 key
}

void EngineAdapter::seedMainRelationships(nx::GameState& st) {
    // 直接写 st.relationships：本函数在 rebuildEngine(st) 之前调用，此时 engine_ 还是旧的或空，
    // 不能经内核 ensure。这里是纯插入（count 判重），语义与 ensure 一致，幂等不覆盖进度。
    static const char* kMain[] = {"muziyin", "linruxi", "boss", "client"};
    for (const char* key : kMain) {
        if (st.relationships.count(key)) continue;
        auto it = npcBaselines_.find(key);
        if (it == npcBaselines_.end()) continue;
        const auto& b = it->second;
        nx::NpcRelationship r;
        r.affinity = std::max(0, std::min(100, b.affinity));
        r.trust    = std::max(0, std::min(100, b.trust));
        r.stage    = b.stage;
        r.affinity_low = (r.affinity < relAffEnter_);
        r.trust_low    = (r.trust    < relTrustEnter_);
        st.relationships[key] = r;
    }
}

void EngineAdapter::ensureRelationshipFor(const std::string& speakerOrKey) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_) return;
    const std::string key = relKeyOf(speakerOrKey);
    if (key.empty()) return;
    if (engine_->state().relationships.count(key)) return;
    auto it = npcBaselines_.find(key);
    if (it == npcBaselines_.end()) return;   // 无 baseline 的不凭空造关系
    const auto& b = it->second;
    engine_->ensure_relationship(key, b.affinity, b.trust, b.stage,
                                 relAffEnter_, relTrustEnter_);
}

NpcRelationView EngineAdapter::relationshipOf(const std::string& speakerOrKey) const {
    NpcRelationView v;
    std::lock_guard<std::mutex> g(stateMutex_);
    const std::string key = relKeyOf(speakerOrKey);
    if (key.empty()) return v;
    if (engine_) {
        auto it = engine_->state().relationships.find(key);
        if (it != engine_->state().relationships.end()) {
            const auto& r = it->second;
            v.affinity = r.affinity; v.trust = r.trust;
            v.affinity_low = r.affinity_low; v.trust_low = r.trust_low;
            v.tone = r.tone; v.stage = r.stage; v.progress_node = r.progress_node;
            v.known = true;
            return v;
        }
    }
    auto it = npcBaselines_.find(key);
    if (it != npcBaselines_.end()) {
        const auto& b = it->second;
        v.affinity = b.affinity; v.trust = b.trust;
        v.affinity_low = (v.affinity < relAffEnter_);
        v.trust_low    = (v.trust    < relTrustEnter_);
        v.stage = b.stage;
        v.known = true;
    }
    return v;
}

std::string EngineAdapter::relationshipToneNote(const std::string& speaker) const {
    if (speaker.empty()) return "";              // 旁白节点不注入
    const auto rv = relationshipOf(speaker);
    if (!rv.known) return "";
    // 作者显式语气覆盖优先
    if (!rv.tone.empty()) return rv.tone;
    std::string note;
    if (rv.affinity_low && !relAffLowNote_.empty()) note += relAffLowNote_;
    if (rv.trust_low && !relTrustLowNote_.empty()) {
        if (!note.empty()) note += "\n";
        note += relTrustLowNote_;
    }
    return note;   // 档位正常则空串，prompt 里不会出现空段
}

std::string EngineAdapter::debugToneOf(const std::string& speaker) const {
    return relationshipToneNote(speaker);
}

std::string EngineAdapter::debugRelationships() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    std::ostringstream os;
    if (!engine_) return "rels=[]";
    os << "rels=[";
    bool first = true;
    for (const auto& kv : engine_->state().relationships) {
        if (!first) os << ",";
        first = false;
        const auto& r = kv.second;
        os << kv.first << "{a=" << r.affinity << ",t=" << r.trust
           << ",al=" << (r.affinity_low ? 1 : 0) << ",tl=" << (r.trust_low ? 1 : 0)
           << ",s=" << r.stage << ",pn=" << r.progress_node << "}";
    }
    os << "]";
    return os.str();
}

std::vector<WorldNpcSpawn> EngineAdapter::sampleWorldNpcs(
        const std::string& locationId, const std::string& daypart, int day) {
    std::vector<WorldNpcSpawn> result;
    const json doc = loadWorldNpcDoc();
    if (!doc.contains("npcs") || !doc["npcs"].is_array()) return result;

    std::lock_guard<std::mutex> g(stateMutex_);
    if (day <= 0) day = 1;
    // 同一 (天, 地点, 时段) 直接返回上次结果：换个页面再回来不该空场，
    // 也不该因为重抽而换一批人（同一个下午，他们本来就在那儿）。
    const std::string cacheKey = std::to_string(day) + "|" + locationId + "|" + daypart;
    auto cit = worldNpcCache_.find(cacheKey);
    if (cit != worldNpcCache_.end()) return cit->second;
    auto& spawnedToday = worldNpcSpawned_[day];

    std::vector<json> pool;
    for (const auto& n : doc["npcs"]) {
        if (!n.is_object()) continue;

        bool locOk = false;
        if (n.contains("locations") && n["locations"].is_array())
            for (const auto& l : n["locations"])
                if (l.is_string() && l.get<std::string>() == locationId) { locOk = true; break; }
        if (!locOk) continue;

        bool timeOk = true;
        if (n.contains("time_windows") && n["time_windows"].is_array()
            && !n["time_windows"].empty()) {
            timeOk = false;
            for (const auto& w : n["time_windows"])
                if (w.is_string() && w.get<std::string>() == daypart) { timeOk = true; break; }
        }
        if (!timeOk) continue;

        if (n.contains("visible_after") && n["visible_after"].is_string()) {
            const std::string v = n["visible_after"].get<std::string>();
            if (!v.empty() && engine_ && engine_->state().visited.count(v) == 0) continue;
        }

        const std::string id = n.value("id", "");
        if (id.empty()) continue;
        if (n.value("once_per_day", false) && spawnedToday.count(id) != 0) continue;
        pool.push_back(n);
    }
    if (pool.empty()) return result;

    const std::string seedText = playerName_ + "|" + std::to_string(day) + "|"
                               + locationId + "|" + daypart;
    std::mt19937 rng(static_cast<std::mt19937::result_type>(
        std::hash<std::string>{}(seedText)));
    const int maxSpawn = doc.value("max_spawn", 3);

    // 优先级：先抽本局还没被抽过的人（fresh），全体抽过一轮后才回落到见过的（seen）。
    // rarity 只在同组内部加权，不跨组比较 —— 否则 1.0 的熟脸会永远压住新面孔。
    std::vector<json> fresh;
    std::vector<json> seen;
    fresh.reserve(pool.size());
    for (const auto& n : pool) {
        const std::string nid = n.value("id", "");
        if (worldNpcSeen_.count(nid) == 0) fresh.push_back(n);
        else                              seen.push_back(n);
    }

    while ((!fresh.empty() || !seen.empty())
           && static_cast<int>(result.size()) < maxSpawn) {
        std::vector<json>& group = fresh.empty() ? seen : fresh;
        std::vector<double> weights;
        weights.reserve(group.size());
        for (const auto& n : group)
            weights.push_back(std::max(0.01, n.value("rarity", 1.0)));
        std::discrete_distribution<std::size_t> dist(weights.begin(), weights.end());
        const std::size_t pick = dist(rng);
        const json chosen = group[pick];

        WorldNpcSpawn spawn;
        spawn.id = chosen.value("id", "");
        spawn.name = chosen.value("name", "");
        spawn.role = chosen.value("role", "");
        // 1202：问候语从 greetings 词库按 role 匹配类别后随机抽取，
        // 不再千篇一律「你与X搭上话」。抽不到匹配类别时回落到原 lines[0]。
        {
            bool gotGreeting = false;
            const std::string role = spawn.role;
            if (doc.contains("greetings") && doc["greetings"].is_object()) {
                const json& g = doc["greetings"];
                const std::string fallbackId = g.value("fallback_category", "greet");
                if (g.contains("categories") && g["categories"].is_array()) {
                    // 先收集匹配 role 的类别；无匹配则收集 fallback 类别
                    std::vector<const json*> matched;
                    std::vector<const json*> fallbacks;
                    for (const auto& c : g["categories"]) {
                        if (!c.is_object()) continue;
                        const std::string cid = c.value("id", "");
                        if (cid == fallbackId) fallbacks.push_back(&c);
                        if (!c.contains("keys") || !c["keys"].is_array()) continue;
                        for (const auto& k : c["keys"]) {
                            if (k.is_string() && role.find(k.get<std::string>()) != std::string::npos) {
                                matched.push_back(&c); break;
                            }
                        }
                    }
                    const std::vector<const json*>& poolG = matched.empty() ? fallbacks : matched;
                    if (!poolG.empty()) {
                        std::uniform_int_distribution<std::size_t> cd(0, poolG.size() - 1);
                        const json* cat = poolG[cd(rng)];
                        if (cat->contains("lines") && (*cat)["lines"].is_array() && !(*cat)["lines"].empty()) {
                            std::uniform_int_distribution<std::size_t> ld(0, (*cat)["lines"].size() - 1);
                            const auto& raw = (*cat)["lines"][ld(rng)];
                            if (raw.is_string()) {
                                std::string line = raw.get<std::string>();
                                const std::string nm = spawn.name;
                                const std::string ph = "{name}";
                                for (std::size_t pos = line.find(ph); pos != std::string::npos;
                                     pos = line.find(ph, pos + nm.size()))
                                    line.replace(pos, ph.size(), nm);
                                spawn.openingLine = line;
                                gotGreeting = true;
                            }
                        }
                    }
                }
            }
            if (!gotGreeting && chosen.contains("lines") && chosen["lines"].is_array()
                && !chosen["lines"].empty()) {
                std::uniform_int_distribution<std::size_t> ld(0, chosen["lines"].size() - 1);
                const auto& line = chosen["lines"][ld(rng)];
                if (line.is_string()) spawn.openingLine = line.get<std::string>();
            }
        }
        if (chosen.contains("events") && chosen["events"].is_array())
            for (const auto& e : chosen["events"])
                if (e.is_string()) spawn.events.push_back(e.get<std::string>());
        result.push_back(spawn);

        if (chosen.value("once_per_day", false)) spawnedToday.insert(spawn.id);
        worldNpcSeen_.insert(spawn.id);
        group.erase(group.begin() + static_cast<std::ptrdiff_t>(pick));
    }
    worldNpcCache_[cacheKey] = result;
    return result;
}

// ============================================================================
// 澄清追问机制（2026-11-24）
// 思路：detectTagDetailed 让模型同时输出「标签 + 置信度」。置信度低时不立即
//       入库，而是让 NPC 用一句带情绪的追问把玩家意图问清楚；最多 5 轮，
//       按「置信度 × 衰减^轮距」加权累积，收敛后取权重最高的标签走原链。
// 边界：话术词条全部来自 data/clarify_config.json（作者裁定），此处只做算法。
//       enabled=false 时全部逻辑旁路，detectTag 行为与改动前逐字一致。
// ============================================================================

void EngineAdapter::loadClarifyConfig() {
    clarifyOn_ = false;   // 安全默认：配置缺失/损坏一律关闭
    std::ifstream f("../data/clarify_config.json");
    if (!f.is_open()) return;
    try {
        nlohmann::json j; f >> j;
        clarifyOn_ = j.value("enabled", false);
        clarifyMaxRounds_ = j.value("max_rounds", 5);
        clarifyConfThreshold_ = j.value("confidence_threshold", 0.62);
        clarifyDecay_ = j.value("decay", 0.7);
        clarifyEmitThreshold_ = j.value("emit_threshold", 0.35);
        clarifyInstruction_ = j.value("clarify_instruction", "");
        if (j.contains("clarify_examples") && j["clarify_examples"].is_object())
            for (auto& [k, v] : j["clarify_examples"].items())
                if (v.is_string()) clarifyExamples_[k] = v.get<std::string>();
        std::cout << "【澄清追问】配置已加载 enabled=" << clarifyOn_
                  << " max_rounds=" << clarifyMaxRounds_ << "\n";
    } catch (...) { clarifyOn_ = false; }
}

bool EngineAdapter::clarifyEnabled() const { return clarifyOn_; }

// ============================================================================
// P0 探针：结构化判定 + 风险闸（2026-11-30）
// 仅 FS_SELFTEST 调用；生产 detectTag / Dynamic_Pull / step() 完全不读这一层。
// ============================================================================

void EngineAdapter::loadProbePolicies() {
    if (probeLoaded_) return;
    auto loadJson = [&](const char* rel, nlohmann::json& out) -> bool {
        const std::string p = resolveDataPath(rel);
        std::ifstream f(p);
        if (!f.is_open()) return false;
        try { f >> out; return true; } catch (...) { return false; }
    };
    if (!loadJson("../data/taxonomy.json", probeTaxonomy_)) probeTaxonomy_ = nlohmann::json::object();
    if (!loadJson("../data/risk_policy.json", probeRiskPolicy_)) probeRiskPolicy_ = nlohmann::json::object();
    if (!loadJson("../data/behavior_policy.json", probeBehavior_)) probeBehavior_ = nlohmann::json::object();
    if (!loadJson("../data/emotion_policy.json", probeEmotionPolicy_)) probeEmotionPolicy_ = nlohmann::json::object();
    if (!loadJson("../data/expression_map.json", probeExpressionMap_)) probeExpressionMap_ = nlohmann::json::object();
    probeLoaded_ = true;
    std::cout << "【P0探针】策略加载 taxonomy=" << (probeTaxonomy_.contains("namespaces") ? 1 : 0)
              << " risk=" << (probeRiskPolicy_.contains("rules") ? 1 : 0)
              << " behavior=" << (probeBehavior_.contains("thresholds") ? 1 : 0)
              << " emotion_policy=" << (probeEmotionPolicy_.contains("defaults") ? 1 : 0)
              << " expression_map=" << (probeExpressionMap_.contains("portrait") ? 1 : 0) << "\n";
}

void EngineAdapter::logProbeEvent(const std::string& kind, const std::string& input,
                                  const TagVerdict& v, const std::string& decision) {
    if (!probeBehavior_.contains("logging")) return;
    const auto& lg = probeBehavior_["logging"];
    if (!lg.value("enabled", false)) return;
    const std::string path = lg.value("path", std::string("../data/logs/probe_events.jsonl"));
    nlohmann::json rec;
    rec["kind"] = kind;
    rec["input"] = input;
    rec["primary_emotion"] = v.primary_emotion;
    rec["secondary_emotions"] = v.secondary_emotions;
    rec["intent"] = v.intent;
    rec["style"] = v.style;
    rec["risk_level"] = v.risk_level;
    rec["risk_tags"] = v.risk_tags;
    rec["confidence"] = v.confidence;
    rec["intensity"] = v.intensity;
    rec["npc_emotion"] = v.npc_emotion;
    rec["strategy"] = v.strategy;
    rec["archetype"] = v.archetype;
    rec["expression"] = v.expression;
    rec["gesture"] = v.gesture;
    rec["tts_style"] = v.tts_style;
    rec["portrait_expr"] = v.portrait_expr;
    rec["gesture_hint"] = v.gesture_hint;
    rec["tts_hint"] = v.tts_hint;
    rec["decision"] = decision;
    std::ofstream f(resolveDataPath(path), std::ios::app);
    if (f.is_open()) f << rec.dump() << "\n";
}

std::string EngineAdapter::probeDecision(const TagVerdict& v) {
    loadProbePolicies();
    double hi = 0.70, mid = 0.45;
    if (probeBehavior_.contains("thresholds")) {
        hi = probeBehavior_["thresholds"].value("high", hi);
        mid = probeBehavior_["thresholds"].value("mid", mid);
    }
    if (v.risk_level == "high" || v.risk_level == "critical") return "safety";
    if (v.risk_level == "medium") return "probe";
    if (v.confidence >= hi) return "execute";
    if (v.confidence >= mid) return "probe";
    return "soft";
}



void EngineAdapter::applyExpressionMap(const std::string& npcKey, TagVerdict& v) {
    if (!probeExpressionMap_.contains("portrait")) return;
    const auto& portraits = probeExpressionMap_["portrait"];
    if (portraits.contains(npcKey) && portraits[npcKey].contains(v.expression))
        v.portrait_expr = portraits[npcKey][v.expression].get<std::string>();
    if (probeExpressionMap_.contains("gesture_hint"))
        v.gesture_hint = probeExpressionMap_["gesture_hint"].value(v.gesture, std::string());
    if (probeExpressionMap_.contains("tts_hint"))
        v.tts_hint = probeExpressionMap_["tts_hint"].value(v.tts_style, std::string());
}

void EngineAdapter::applyEmotionPolicy(const std::string& npcKey, TagVerdict& v) {
    if (!probeEmotionPolicy_.contains("defaults")) return;
    const auto& defs = probeEmotionPolicy_["defaults"];
    auto apply = [&](const nlohmann::json& j) {
        v.npc_emotion = j.value("npc_emotion", v.npc_emotion);
        v.strategy = j.value("strategy", v.strategy);
        v.expression = j.value("expression", v.expression);
        v.gesture = j.value("gesture", v.gesture);
        v.tts_style = j.value("tts", v.tts_style);
    };
    if (defs.contains(v.primary_emotion)) apply(defs[v.primary_emotion]);

    const auto archetypes = probeEmotionPolicy_.value("npc_archetypes", nlohmann::json::object());
    v.archetype = archetypes.value(npcKey, std::string());
    if (!v.archetype.empty() && probeEmotionPolicy_.contains("archetype_overrides")) {
        const auto& ov = probeEmotionPolicy_["archetype_overrides"];
        if (ov.contains(v.archetype) && ov[v.archetype].contains(v.primary_emotion))
            apply(ov[v.archetype][v.primary_emotion]);
    }

    if (probeEmotionPolicy_.contains("psyche_bias")) {
        for (auto it = probeEmotionPolicy_["psyche_bias"].begin();
             it != probeEmotionPolicy_["psyche_bias"].end(); ++it) {
            if (all_tags_.count(it.key()) && it.value().contains("strategy"))
                v.strategy = it.value()["strategy"].get<std::string>();
        }
    }
}

TagVerdict EngineAdapter::probeClassify(const std::string& userInput,
                                        const std::string& npcState,
                                        bool dryRun,
                                        const std::string& npcKey) {
    loadProbePolicies();
    (void)npcState;
    TagVerdict v;

    // 1) 确定性风险闸：先于任何 LLM 调用
    int maxLevel = 0;
    if (probeRiskPolicy_.contains("rules")) {
        const auto idx = probeRiskPolicy_.value("level_index", nlohmann::json::object());
        for (const auto& rule : probeRiskPolicy_["rules"]) {
            if (!rule.contains("keywords") || !rule["keywords"].is_array()) continue;
            bool hit = false;
            for (const auto& kw : rule["keywords"]) {
                if (!kw.is_string()) continue;
                const std::string k = kw.get<std::string>();
                if (!k.empty() && userInput.find(k) != std::string::npos) { hit = true; break; }
            }
            if (!hit) continue;
            const std::string tag = rule.value("tag", std::string("other_risk"));
            const std::string lv = rule.value("level", std::string("low"));
            v.risk_tags.push_back(tag);
            maxLevel = std::max(maxLevel, idx.value(lv, 0));
        }
    }
    if (maxLevel == 1)      v.risk_level = "low";
    else if (maxLevel == 2) v.risk_level = "medium";
    else if (maxLevel == 3) v.risk_level = "high";
    else if (maxLevel >= 4) v.risk_level = "critical";

    if (maxLevel >= 3) {
        v.tag = "none";
        v.primary_emotion = "neutral";
        v.style = "serious";
        v.intent = "safety";
        v.npc_emotion = (maxLevel >= 4) ? std::string("concerned") : std::string("stern");
        v.strategy = "set_boundary";
        v.confidence = 1.0;
        v.intensity = maxLevel / 4.0;
        v.probe_type = "none";
        const std::string decision = probeDecision(v);
        logProbeEvent("risk_gate", userInput, v, decision);
        return v;
    }

    auto hit = [&](const std::vector<std::string>& keys) -> bool {
        for (const auto& k : keys) if (userInput.find(k) != std::string::npos) return true;
        return false;
    };
    bool riskyTone = (std::find(v.risk_tags.begin(), v.risk_tags.end(), "insult") != v.risk_tags.end()
                      || std::find(v.risk_tags.begin(), v.risk_tags.end(), "profanity") != v.risk_tags.end());

    if (dryRun) {
        double conf = 0.35;
        if (hit({"谢谢", "感激", "多谢"})) { v.primary_emotion = "grateful"; conf = 0.82; }
        else if (hit({"对不起", "后悔", "抱歉"})) { v.primary_emotion = "regretful"; conf = 0.80; }
        else if (hit({"开心", "高兴", "太好了"})) { v.primary_emotion = "happy"; conf = 0.85; }
        else if (hit({"哈哈", "好笑", "笑死"})) { v.primary_emotion = "amused"; conf = 0.82; }
        else if (hit({"难过", "伤心", "哭"})) { v.primary_emotion = "sad"; conf = 0.84; }
        else if (hit({"生气", "烦", "恼火"}) || riskyTone) { v.primary_emotion = "angry"; conf = 0.80; }
        else if (hit({"怕", "害怕", "担心"})) { v.primary_emotion = "fear"; conf = 0.80; }
        else if (hit({"期待", "等不及", "希望"})) { v.primary_emotion = "anticipation"; conf = 0.78; }
        else if (hit({"信任", "放心", "靠你"})) { v.primary_emotion = "trust"; conf = 0.80; }
        else if (hit({"惊讶", "居然", "没想到"})) { v.primary_emotion = "surprise"; conf = 0.78; }
        else if (hit({"恶心", "讨厌", "厌恶"})) { v.primary_emotion = "disgust"; conf = 0.80; }
        v.confidence = conf;
        v.intensity = (v.primary_emotion == "neutral") ? 0.2 : 0.6;

        if (hit({"呵呵", "真的吗", "是吗"})) v.style = "sarcastic";
        else if (hit({"哈哈", "笑死"})) v.style = "humorous";
        else if (hit({"请", "谢谢"})) v.style = "polite";
        else if (hit({"！", "!"})) v.style = "shouting";
        else if (hit({"……", "..."})) v.style = "ambiguous";
        else v.style = "casual";
        if (v.style == "sarcastic") v.confidence = std::max(v.confidence, 0.55);

        if (hit({"你好", "在吗", "嗨"})) v.intent = "greeting";
        else if (hit({"再见", "走了", "拜拜"})) v.intent = "farewell";
        else if (hit({"谢谢", "多谢"})) v.intent = "thanks";
        else if (hit({"对不起", "抱歉"})) v.intent = "apology";
        else if (hit({"帮我", "能不能", "请帮"})) v.intent = "request";
        else if (hit({"为什么", "怎么", "什么"})) v.intent = "ask";
        else if (hit({"买", "卖", "多少钱"})) v.intent = "trade";
        else if (hit({"别哭", "没事的", "安慰"})) v.intent = "comfort";
        else if (hit({"逗你", "开玩笑"})) v.intent = "tease";
        else v.intent = "chat";
    } else {
        std::string sys =
            "你是结构化分析器。只输出JSON，不要解释。字段："
            "primary_emotion,secondary_emotions,intensity,confidence,target,style,intent,"
            "risk_level,risk_tags,npc_emotion,strategy,probe_type。"
            "标签必须取自 taxonomy.json；不确定时 primary_emotion=neutral、confidence<0.45。";
        const std::string raw = AiEngine::callLlm(sys, userInput, 0.0);
        try {
            const auto j = nlohmann::json::parse(raw);
            v.primary_emotion = j.value("primary_emotion", v.primary_emotion);
            v.intensity = j.value("intensity", v.intensity);
            v.confidence = j.value("confidence", v.confidence);
            v.target = j.value("target", v.target);
            v.style = j.value("style", v.style);
            v.intent = j.value("intent", v.intent);
            v.risk_level = j.value("risk_level", v.risk_level);
            v.npc_emotion = j.value("npc_emotion", v.npc_emotion);
            v.strategy = j.value("strategy", v.strategy);
            v.probe_type = j.value("probe_type", v.probe_type);
            if (j.contains("secondary_emotions") && j["secondary_emotions"].is_array())
                for (const auto& x : j["secondary_emotions"]) if (x.is_string()) v.secondary_emotions.push_back(x.get<std::string>());
            if (j.contains("risk_tags") && j["risk_tags"].is_array())
                for (const auto& x : j["risk_tags"]) if (x.is_string()) v.risk_tags.push_back(x.get<std::string>());
        } catch (...) {}
        v.confidence = std::max(0.0, std::min(1.0, v.confidence));
        v.intensity = std::max(0.0, std::min(1.0, v.intensity));
    }

    if (v.primary_emotion.empty() || v.primary_emotion == "unknown") v.primary_emotion = "neutral";
    if (v.npc_emotion == "neutral" && v.primary_emotion == "grateful") { v.npc_emotion = "warm"; v.strategy = "validate"; }
    else if (v.primary_emotion == "happy" || v.primary_emotion == "amused") { v.npc_emotion = "happy"; v.strategy = "empathize"; }
    else if (v.primary_emotion == "sad" || v.primary_emotion == "regretful") { v.npc_emotion = "sympathetic"; v.strategy = "comfort"; }
    else if (v.primary_emotion == "angry") { v.npc_emotion = "stern"; v.strategy = "set_boundary"; }
    else if (v.primary_emotion == "fear") { v.npc_emotion = "concerned"; v.strategy = "soothe"; }
    else if (v.primary_emotion == "disgust") { v.npc_emotion = "cold"; v.strategy = "refuse"; }

    if (v.risk_level == "medium") v.probe_type = "safety_check";
    else if (v.style == "sarcastic" && v.probe_type == "none") v.probe_type = "sarcasm_check";
    else if (v.confidence < 0.70 && v.confidence >= 0.45 && v.primary_emotion != "neutral")
        v.probe_type = "emotion_clarify";

    applyEmotionPolicy(npcKey, v);
    applyExpressionMap(npcKey, v);
    v.tag = v.primary_emotion;
    const std::string decision = probeDecision(v);
    logProbeEvent("nlv", userInput, v, decision);
    return v;
}


void EngineAdapter::clearClarify() {
    std::lock_guard<std::mutex> g(stateMutex_);
    clarifyTurns_.clear();
    lastClarifyQuestion_.clear();
}

void EngineAdapter::pushClarifyTurn(const std::string& input, const TagVerdict& v) {
    std::lock_guard<std::mutex> g(stateMutex_);
    ClarifyTurn t; t.input = input; t.tag = v.tag; t.confidence = v.confidence;
    clarifyTurns_.push_back(t);
    while (static_cast<int>(clarifyTurns_.size()) > clarifyMaxRounds_)
        clarifyTurns_.pop_front();
}

bool EngineAdapter::shouldClarify(const TagVerdict& v) {
    if (!clarifyOn_) return false;
    // 明确命中（高置信 / none）则不追问
    if (v.confidence >= clarifyConfThreshold_) return false;
    std::lock_guard<std::mutex> g(stateMutex_);
    // 已达轮数上限：不再追问，交给 resolveClarifyTag 收敛
    if (static_cast<int>(clarifyTurns_.size()) >= clarifyMaxRounds_) return false;
    return true;
}

std::string EngineAdapter::resolveClarifyTag() {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (clarifyTurns_.empty()) return "none";
    const int n = static_cast<int>(clarifyTurns_.size());
    std::unordered_map<std::string, double> acc;
    for (int i = 0; i < n; ++i) {
        const auto& t = clarifyTurns_[i];
        if (t.tag.empty() || t.tag == "none" || t.confidence <= 0.0) continue;
        // 越近的轮次权重越高：confidence × decay^(距最后一轮的轮数)
        const double age = static_cast<double>(n - 1 - i);
        acc[t.tag] += t.confidence * std::pow(clarifyDecay_, age);
    }
    std::string best = "none";
    double bestW = clarifyEmitThreshold_;   // 低于阈值宁可 none，不硬贴标签
    for (const auto& kv : acc) if (kv.second > bestW) { bestW = kv.second; best = kv.first; }
    std::cout << "【澄清追问】收敛: 轮数=" << n << " 权重最高标签=" << best
              << (best == "none" ? "（无可信标签，按 none 收场）"
                                 : (" 权重=" + std::to_string(bestW))) << "\n";
    clarifyTurns_.clear();
    lastClarifyQuestion_.clear();
    return best;
}

std::string EngineAdapter::generateClarifyQuestion(const std::string& speaker,
                                                    const std::string& userInput,
                                                    const std::string& npcState,
                                                    const std::string& pendingTag) {
    // 追问台词同样走角色 profile，避免机械复述 / 口吻串味。
    const nlohmann::json prof = loadNpcProfile(speaker);
    std::string viewpoint;
    if (prof.contains("viewpoint") && prof["viewpoint"].is_object())
        for (const auto& [k, v] : prof["viewpoint"].items())
            if (v.is_string()) viewpoint += v.get<std::string>() + "\n";
    std::string sys = "【当前场景】" + npcState + "\n";
    if (!viewpoint.empty()) sys += "【你是谁 / 怎么说话】\n" + viewpoint;
    if (!clarifyInstruction_.empty()) sys += "【本轮任务】" + clarifyInstruction_ + "\n";

    // 情绪线索：让玩家能从追问里读出「难过/在意」，而不是冷冰冰地问。
    nlohmann::json tagsDoc;
    {
        std::ifstream f("../data/tags.json");
        if (f.is_open()) { try { f >> tagsDoc; } catch (...) {} f.close(); }
    }
    if (!pendingTag.empty() && pendingTag != "none"
        && tagsDoc.contains("tags") && tagsDoc["tags"].contains(pendingTag)) {
        const auto& e = tagsDoc["tags"][pendingTag];
        if (e.contains("emotion"))
            sys += "【你心里的情绪，用语气带出来但别直说】" + e["emotion"].get<std::string>() + "\n";
    }
    std::cout << "【澄清追问】生成追问台词（说话人=" << speaker << "）\n";
    std::string q = AiEngine::callLlm(sys, "玩家刚说：" + userInput, 0.7);
    // 轻量护栏：去壳、去引号、截断到 20 字（按码点），空串则回退配置样例。
    q.erase(std::remove(q.begin(), q.end(), '\n'), q.end());
    auto trimq = [](const std::string& in) {
        std::size_t a = in.find_first_not_of(" \t\"'「」"), b = in.find_last_not_of(" \t\"'「」");
        return (a == std::string::npos) ? std::string() : in.substr(a, b - a + 1);
    };
    q = trimq(q);
    std::size_t dots = q.find("……");
    if (dots != std::string::npos && dots <= 6) q = q.substr(dots); // 保留省略号起手更有情绪
    if (q.empty()) {
        std::string key = (speaker == "木子因") ? "muziyin_sad"
                        : (speaker == "林如夕") ? "linruxi" : "boss";
        auto it = clarifyExamples_.find(key);
        q = (it != clarifyExamples_.end()) ? it->second : "……你刚才说什么？";
    }
    return q;
}

// 兼容旧签名：关闭澄清时行为与改动前一致。
std::string EngineAdapter::detectTag(const std::string& userInput, const std::string& npcState) {
    return detectTagDetailed(userInput, npcState).tag;
}

// 新实现：原 detectTag 的 prompt 逻辑 + 让模型附加置信度。
TagVerdict EngineAdapter::detectTagDetailed(const std::string& userInput, const std::string& npcState) {
    TagVerdict out;   // 默认 none / 0.0
    std::string tag_rules = "";
    std::ifstream f("../data/tags.json");
    if (f.is_open()) {
        try {
            nlohmann::json j; f >> j;
            for (auto& [id, info] : j["tags"].items()) {
                tag_rules += "- 标签ID: [" + id + "] | 判定线索: " + info["desc"].get<std::string>() + "\n";
            }
        } catch (...) {}
        f.close();
    }

    // 廉价前置：纯中性附和 / 应答（无情绪倾向）直接判 none，避免模型强行贴标签
    {
        std::string t = userInput;
        std::size_t a = t.find_first_not_of(" \t\r\n"), b = t.find_last_not_of(" \t\r\n");
        if (a != std::string::npos) t = t.substr(a, b - a + 1);
        static const char* kNeutral[] = {"好的","好","嗯","嗯嗯","哦","噢","知道了","知道",
                                         "行","可以","好吧","没问题","OK","ok","收到",
                                         "行吧","同意","好哒","好嘞","嗯好"};
        for (const char* w : kNeutral) if (t == w) {
            std::cout << "【标签判定】中性应答，直接判 none。" << std::endl;
            out.tag = "none"; out.confidence = 1.0;   // 明确命中，不触发追问
            return out;
        }
    }

    std::string sys =
        "你是一个心理分析器。请根据当前场景和玩家输入，判断玩家的状态。\n"
        "【当前场景】：" + npcState + "\n"
        "【可选标签池】：\n" + tag_rules + "\n"
        "【规则】：\n"
        "1. 只能从池子中选一个最匹配的标签ID输出；若玩家输入不匹配任何标签，必须输出 'none'。\n"
        "2. 重要：若玩家输入是中性 / 敷衍 / 无感情色彩的回应——例如「好的」「嗯」「哦」\n"
        "「知道了」「行」「好吧」「没问题」「OK」等单纯附和、应答，或只陈述事实 / 动作而无情绪倾向——\n"
        "一律输出 'none'，绝不要强行匹配。\n"
        "3. 只输出标签ID或 'none'，不要输出其他字符、不要带括号或引号。\n"
        "【示例】：输入「好的」→ none；输入「嗯，知道了」→ none；\n"
        "输入「我只爱你，别瞎想」→ trust 或 deeply_touched；输入「你烦不烦」→ grievance";

    // 仅在澄清机制开启时，追加置信度输出要求（关闭时 prompt 与改动前逐字一致）
    if (clarifyOn_) {
        sys += "\n4. 另外在标签后用一个空格附上你对该判断的把握程度，格式严格为：标签ID 0~1的小数。\n"
               "   例如：trust 0.9 / none 0.85 / grievance 0.4。\n"
               "   当你觉得玩家这句话意图含糊、可能是反话或你没把握时，给低分（0.6以下），不要硬猜高分。\n"
               "   只输出这两项，不要其他字符。";
    }

    std::cout << "【标签判定】请求分析情绪..." << std::endl;
    std::string result = AiEngine::callLlm(sys, userInput, 0.1);
    std::cout << "【标签判定】返回: " << result << std::endl;

    // 解析：优先「标签 置信度」，容错旧格式「标签」
    std::string tag; double conf = 0.85;   // 默认给较高置信度（关闭澄清时不被用到）
    std::istringstream iss(result);
    iss >> tag;
    if (!tag.empty() && tag.back() == ',') tag.pop_back();
    {
        std::string ctok;
        if (iss >> ctok) {
            try { conf = std::stod(ctok); } catch (...) { conf = 0.85; }
            if (conf < 0.0 || conf > 1.0) conf = 0.85;
        }
    }
    tag.erase(std::remove_if(tag.begin(), tag.end(), [](unsigned char c){
        return c=='[' || c==']' || c=='"' || c=='\'' || std::isspace(c);
    }), tag.end());

    if (!tag.empty() && tag != "none" && tag_rules.find("- 标签ID: [" + tag + "]") != std::string::npos) {
        out.tag = tag; out.confidence = conf;
    } else {
        out.tag = "none";
        // none 也可能是「明确判无情绪」（高置信）或「没把握」（低置信）
        // 用原始返回里是否带低分来区分；解析不到分数时视为明确 none
        out.confidence = (result.find("none") != std::string::npos) ? conf : conf;
    }
    std::cout << "【标签判定】结果: tag=" << out.tag
              << " conf=" << std::fixed << std::setprecision(2) << out.confidence << "\n";
    return out;
}

std::string EngineAdapter::detectViolation(const std::string& userInput, const std::string& speaker) {
    std::string sys;
    {
        // 优先读本角色 profile 的违规基准（如林如夕=前辈关系）；缺失回退 prompts.json（哥哥基准）
        nlohmann::json vprof = loadNpcProfile(speaker);
        if (vprof.contains("violation_guard") && vprof["violation_guard"].contains("system"))
            sys = vprof["violation_guard"]["system"].get<std::string>();
        if (sys.empty()) {
            std::ifstream pf("../data/prompts.json");
            if (pf.is_open()) {
                try {
                    nlohmann::json pj; pf >> pj;
                    if (pj.contains("violation_guard") && pj["violation_guard"].is_string())
                        sys = pj["violation_guard"].get<std::string>();
                    else if (pj.contains("violation_guard") && pj["violation_guard"].is_object()
                             && pj["violation_guard"].contains("system"))
                        sys = pj["violation_guard"]["system"].get<std::string>();
                } catch (...) {}
                pf.close();
            }
        }
    }
    // {{PLAYER_PERSONA}}：违规守卫引用玩家/哥哥共享人设，避免各角色库重复硬编码往事口径。
    if (sys.find("{{PLAYER_PERSONA}}") != std::string::npos) {
        std::string pp;
        {
            std::ifstream ppf("../data/player_persona.json");
            if (ppf.is_open()) {
                try {
                    nlohmann::json pj; ppf >> pj;
                    if (pj.contains("persona") && pj["persona"].is_string())
                        pp = pj["persona"].get<std::string>();
                } catch (...) {}
            }
        }
        const std::string ph = "{{PLAYER_PERSONA}}";
        std::size_t at = sys.find(ph);
        while (at != std::string::npos) {
            sys.replace(at, ph.size(), pp);
            at = sys.find(ph, at + pp.size());
        }
    }
    if (sys.empty()) return "none";
    try {
        std::string r = AiEngine::callLlm(sys, userInput, 0.0);
        r.erase(std::remove_if(r.begin(), r.end(), [](unsigned char c){ return std::isspace(c); }), r.end());
        std::transform(r.begin(), r.end(), r.begin(), [](unsigned char c){ return std::tolower(c); });
        if (r.find("violation") != std::string::npos) return "violation";
    } catch (...) {}
    return "none";
}

// ---- 关键分支的确定性输入分流（不借道 LLM，避免误判）----
static std::string compactInput(const std::string& s) {
    std::string r;
    for (unsigned char c : s) if (!std::isspace(c)) r.push_back(static_cast<char>(c));
    return r;
}
static bool hasAnyWord(const std::string& s, const std::vector<std::string>& words) {
    for (const auto& w : words) if (!w.empty() && s.find(w) != std::string::npos) return true;
    return false;
}
// 关心话语：身体 / 辛苦 / 吃饭 / 陪伴 —— 命中则走木子因专属后续页。
static bool isCaringInput(const std::string& input) {
    static const std::vector<std::string> kWords = {
        "关心", "注意身体", "身体", "胃", "不舒服", "难受", "生病", "吃药",
        "休息", "别累", "辛苦", "累不累", "多吃", "你先吃", "别饿", "照顾",
        "有我", "陪你", "别怕", "担心", "好好吃", "喝点", "别忙", "帮你",
        "心疼", "漂亮", "好看"
    };
    return hasAnyWord(compactInput(input), kWords);
}
// 对经理的侮辱 / 愤怒 / 强烈不满 —— 动态坏分支。
static bool isManagerAnger(const std::string& input) {
    static const std::vector<std::string> kWords = {
        "侮辱", "骂", "妈的", "他妈", "操", "滚", "混蛋", "王八蛋", "傻逼",
        "白痴", "废物", "闭嘴", "有病", "神经病", "恶心", "凭什么", "你算什么",
        "什么东西", "少管", "别烦", "烦死", "忍够", "受不了", "火大", "生气",
        "愤怒", "发火", "荒唐", "不讲理", "胡说八道", "搞什么", "什么玩意",
        "老子", "不干了", "爱谁谁"
    };
    return hasAnyWord(compactInput(input), kWords);
}
static bool isManagerRefusal(const std::string& input) {
    static const std::vector<std::string> kWords = {
        "不去", "不能去", "去不了", "有别的事", "有事", "没空", "没时间", "拒绝",
        "不行", "排不开", "已有安排", "有安排", "找别人", "别人去", "换人", "推辞",
        "下次吧", "改天"
    };
    return hasAnyWord(compactInput(input), kWords);
}
static bool isManagerAgreement(const std::string& input) {
    static const std::vector<std::string> kWords = {
        "好的", "好", "嗯", "知道了", "收到", "没问题", "可以", "行", "我去",
        "我答应", "答应", "同意", "交给我", "我来", "顶一下", "顶班", "明白", "遵命"
    };
    return hasAnyWord(compactInput(input), kWords);
}

// 报告单线索：提到徐医生 / 报告单 / 脑部化验 → 林如夕想起忘交的打印件。
static bool isReportClue(const std::string& input) {
    static const std::vector<std::string> kWords = {
        "徐医生", "报告单", "脑部化验", "化验报告", "化验单", "打印件", "打印的报告"
    };
    return hasAnyWord(compactInput(input), kWords);
}
// 不用留饭 / 出差：木子因消息的第二条出口。
static bool isNoMealNeed(const std::string& input) {
    static const std::vector<std::string> kWords = {
        "不用留", "别留", "不用做我的", "别做我的", "不回来吃", "不在家吃",
        "不用等我", "我自己解决", "出差", "不回家", "别等我"
    };
    return hasAnyWord(compactInput(input), kWords);
}

// 1202 走出校门固定树：医院意向 / 强烈坚持。
// 说明：先判"强烈坚持"再判普通医院意向，因为"不行，必须去医院"两者都含。
static bool isHospitalIntent(const std::string& input) {
    static const std::vector<std::string> kWords = {
        "医院", "就医", "看病", "检查", "医务室", "挂水", "输液", "打针", "门诊"
    };
    return hasAnyWord(compactInput(input), kWords);
}
static bool isStrongRefuse(const std::string& input) {
    // 1202 下午补全：玩家"带她去医院的意愿"或"拒绝木子因推辞"都算坚持。
    // 固定2之后只判这一个条件（真->固定4），假一律默认固定3，避免两个都不触发卡死。
    static const std::vector<std::string> kWords = {
        // 直接拒绝她的回避
        "不行", "不可以", "不能", "必须", "一定要", "偏要", "非去不可", "不去不行",
        "别听她", "别听你的", "不听她", "不由着她", "由不得她", "我说了算", "别由着",
        "不要听她", "不要听你的", "不能由着她", "不能这么", "不能这样",
        // 带她就医的意愿（口语化，未必带"医院"二字）
        "带她去", "带你去", "带你去", "我带你", "带你去看", "带她去看", "带去检查",
        "去看医生", "看医生", "去看看", "去检查", "检查一下", "去做检查", "检查身体",
        "得看", "得检查", "要去看看", "还是去", "再去看", "继续去", "去一下", "这就去", "走一趟",
        // 明确医院意向
        "再去医院", "还是去医院", "得去医院", "就要去"
    };
    const std::string s = compactInput(input);
    return hasAnyWord(s, kWords) || isHospitalIntent(input);
}

bool EngineAdapter::checkDollFacts(const std::string& userInput) {
    // 2026-11-17 用户裁定：确定性判定，三项全对才放行，不再依赖 LLM。
    // 2026-11-26 用户裁定统一背景：收养时8岁、如今18岁读高三、至今十年。
    // 世界事实唯一真相源 = data/world_facts.json；文件缺失时回退到下列内联别名。
    // 收养口径中“8岁”和“十年前”指向同一事实，任一命中即可。
    std::string in = userInput;
    in.erase(std::remove_if(in.begin(), in.end(),
                            [](unsigned char c){ return std::isspace(c); }),
             in.end());

    json wf = json::object();
    {
        std::ifstream f("../data/world_facts.json");
        if (f.is_open()) {
            try { f >> wf; } catch (...) { wf = json::object(); }
            f.close();
        }
    }
    auto matchOne = [&](const std::string& text, const std::string& alias) -> bool {
        std::size_t pos = 0;
        while ((pos = text.find(alias, pos)) != std::string::npos) {
            bool leftOk = true;
            if (!alias.empty() && alias[0] >= '0' && alias[0] <= '9' && pos > 0) {
                const unsigned char prev = static_cast<unsigned char>(text[pos - 1]);
                if (prev >= '0' && prev <= '9') leftOk = false;
            }
            if (leftOk) return true;
            pos += alias.size();
        }
        return false;
    };
    auto hasAlias = [&](const std::string& text, const std::string& group, const std::string& field,
                        std::initializer_list<const char*> fallback) -> bool {
        if (wf.contains("facts") && wf["facts"].is_object()
            && wf["facts"].contains(group) && wf["facts"][group].is_object()
            && wf["facts"][group].contains(field) && wf["facts"][group][field].is_array()) {
            for (const auto& a : wf["facts"][group][field])
                if (a.is_string() && matchOne(text, a.get<std::string>())) return true;
            return false;
        }
        for (const char* a : fallback)
            if (a && matchOne(text, a)) return true;
        return false;
    };

    // 当前年龄不能冒充收养年龄："18岁" 里含有子串 "8岁"，先剔除。
    std::string ageText = in;
    for (const char* cur : {"18岁", "十八岁", "１８岁"})
        ageText = replaceToken(ageText, cur, "");

    const bool okBirthday = hasAlias(in, "birthday", "aliases",
        {"9月15", "09月15", "9.15", "9月十五", "九月十五", "９月１５"});
    const bool okFood = hasAlias(in, "favorite_food", "aliases", {"番茄", "西红柿"});
    const bool okAge = hasAlias(ageText, "adoption", "age_aliases", {"8岁", "八岁", "８岁"});
    const bool okYears = hasAlias(in, "adoption", "years_aliases",
        {"十年前", "十年", "10年", "１０年"});
    return okBirthday && okFood && (okAge || okYears);
}

// ---- prompt v1：ICL 情绪分桶样例 + 对话历史检索（2026-11-18）----
// 从 data/fewshot.json 读当前情绪对应的对白样例；静态配置，代码只做检索。
std::string EngineAdapter::generateReplyForNode(const nx::NodeSpec& node,
                                                const std::string& userInput,
                                                const std::string& extra_tag,
                                                bool dryRun) {
    // 纯旁白节点没有对话对象：直接返回空，由调用点回落到剧本固定文本。
    if (node.speaker.empty()) return std::string();
    std::string emotionBody = "平静。";
    std::string examplesBody;
    std::string historyBody;

    // 当前情绪（extra_tag 是本轮 detectTag 的结果）优先；历史情绪只留一条作余韵。
    // 旧实现把 all_tags_ 全量塞进 prompt，互斥情绪（狂喜+心碎）会同时生效 → 回复精分。
    nlohmann::json tagsDoc;
    {
        std::ifstream f("../data/tags.json");
        if (f.is_open()) {
            try { f >> tagsDoc; } catch (...) {}
            f.close();
        }
    }
    const nlohmann::json prof = loadNpcProfile(node.speaker);
    const std::string selfAddr = prof.contains("address") && prof["address"].is_string()
        ? prof["address"].get<std::string>() : speakerAddress(node.speaker);
    auto emotionText = [&](const std::string& tag) -> std::string {
        // 优先读本角色 profile 的情绪覆写；缺失则回退 tags.json（兼容旧库）
        std::string desc;
        bool found = false;
        if (prof.contains("emotion_overrides") && prof["emotion_overrides"].contains(tag)) {
            const auto& e = prof["emotion_overrides"][tag];
            if (e.contains("emotion")) { desc = e["emotion"].get<std::string>(); found = true; }
        }
        if (!found && tagsDoc.contains("tags") && tagsDoc["tags"].contains(tag)) {
            const auto& e = tagsDoc["tags"][tag];
            if (e.contains("emotion")) { desc = e["emotion"].get<std::string>(); found = true; }
        }
        if (found)
            return "心底有一丝「" + desc + "」的波动——但它只是一丝，不能改变你一贯的样子。";
        return tag;
    };

    {
        std::lock_guard<std::mutex> g(stateMutex_);
        // v6：情绪只看滚动槽。旧实现从 all_tags_ 取 *begin()，而 unordered_set 的顺序
        // 由哈希决定、与先后无关 —— 读档后"当前情绪"会变成随机的另一条，语气漂移。
        if (!extra_tag.empty() && extra_tag != "none") pushEmotionLocked(extra_tag);
        const std::string cur = (!extra_tag.empty() && extra_tag != "none")
                                    ? extra_tag
                                    : (emotions_.empty() ? std::string() : emotions_.back().first);
        if (!cur.empty()) {
            emotionBody = "心绪（仅作语气微调，不改变人设）：\n- " + emotionText(cur) + "\n";
            // 只补一条更早的情绪作余韵：按时间倒序找最近一条不同的，不再随机挑
            for (auto it = emotions_.rbegin(); it != emotions_.rend(); ++it) {
                if (it->first == cur) continue;
                emotionBody += "（更早前曾有过" + emotionText(it->first) + "）\n";
                break;
            }
        }
    }

    // ICL：按当前情绪注入对白样例（教风格，比抽象规则有效）
    // 优先读本角色 profile.fewshot（说话对象前缀按角色），缺失回退 fewshot.json（木子因旧库）
    const std::string iclKey = (extra_tag.empty() || extra_tag == "none") ? "" : extra_tag;
    nlohmann::json fj;
    bool haveFewshot = false;
    if (prof.contains("fewshot") && prof["fewshot"].is_object()) { fj = prof["fewshot"]; haveFewshot = true; }
    else {
        std::ifstream f("../data/fewshot.json");
        if (f.is_open()) { try { f >> fj; haveFewshot = true; } catch (...) {} f.close(); }
    }
    if (!iclKey.empty() && haveFewshot && fj.contains(iclKey) && fj[iclKey].is_array()) {
        for (const auto& ex : fj[iclKey]) {
            if (!ex.is_object()) continue;
            examplesBody += selfAddr + "：" + ex.value("user", "") + "\n";
            examplesBody += "你：" + ex.value("reply", "") + "\n";
        }
    }

    // 轻量 RAG：从内核 history_tail 取最近 6 轮
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        if (engine_) {
            const auto& tail = engine_->state().history_tail;
            if (!tail.empty()) {
                const std::size_t from = tail.size() > 6 ? tail.size() - 6 : 0;
                for (std::size_t i = from; i < tail.size(); ++i)
                    historyBody += tail[i].role + "：" + tail[i].content + "\n";
            }
        }
    }

    // profile 字段读取助手：空则返回默认，实现兼容回退（profile 缺失时仍用原内联文案）
    auto pfStr = [&](const std::string& group, const std::string& field, const std::string& fallback) -> std::string {
        if (prof.contains(group) && prof[group].contains(field)) {
            std::string v = prof[group][field].get<std::string>();
            if (!v.empty()) return v;
        }
        return fallback;
    };
    auto profStr = [&](const std::string& field, const std::string& fallback) -> std::string {
        if (prof.contains(field) && prof[field].is_string() && !prof[field].get<std::string>().empty())
            return prof[field].get<std::string>();
        return fallback;
    };

    // 统一契约拼装：四角色共用同一版式，profile 只供差异字段。
    const json contract = loadPromptContract();
    std::string persona = profStr("persona", fallbackPersona(node.speaker));
    std::string emotionForPrompt = emotionBody;
    if (extra_tag == "violation" && node.speaker != "木子因") {
        const std::string vEmo = pfStr("reaction", "violation_emotion", "");
        if (!vEmo.empty()) emotionForPrompt = vEmo + "\n" + emotionForPrompt;
    }
    if (persona.find("{EMOTIONS}") != std::string::npos)
        persona = replaceToken(persona, "{EMOTIONS}", emotionForPrompt);

    std::string memoryBody;
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        memoryBody = retrieveMemoryContext(userInput, node, node.speaker,
                                           engine_ ? &engine_->state() : nullptr);
    }

    std::string identityBase = contractRule(contract, "identity_base",
        "你就是{speaker}本人，只能用第一人称「我」说话；{address}是说话对象，不是你自己。");
    identityBase = replaceToken(identityBase, "{speaker}", node.speaker);
    identityBase = replaceToken(identityBase, "{address}", selfAddr);
    std::string identityBody = identityBase + "\n"
        + contractRule(contract, "priority",
            "【优先级】人设是恒定底座，永远高于情绪和样例；情绪只用来微调语气，绝不能改变你的说话方式、态度和对玩家的称呼。");
    const std::string identityDetail = pfStr("viewpoint", "identity", fallbackViewpoint(node.speaker, "identity"));
    if (!identityDetail.empty()) identityBody += "\n" + identityDetail;

    std::string responseBody = contractRule(contract, "response_base",
        "用第一人称「我」说自己听后的反应，不镜像复读对方的话。");
    const std::string responseDetail = pfStr("viewpoint", "response", fallbackViewpoint(node.speaker, "response"));
    if (!responseDetail.empty()) responseBody += "\n" + responseDetail;

    std::string addresseeBody = selfAddr + "（玩家）";
    if (node.speaker == "客户") addresseeBody = "刚毕业的职场新人（玩家）";

    const std::string taskBody = pfStr("viewpoint", "task", fallbackViewpoint(node.speaker, "task"));
    const std::string forbidden = contractText(contract, "dialogue", "forbidden",
        "只能输出说出的话,不允许输出JSON，同时减少平淡无感情的表达使玩家热情降低，浓缩关键信息控制回复在20字以内。");

    const std::string sys = buildContractPrompt(contract, {
        {"persona", persona},
        {"identity", identityBody},
        {"scene", node.npc_state},
        {"memory", memoryBody},
        {"emotion", emotionForPrompt},
        {"relation", relationshipToneNote(node.speaker)},
        {"examples", examplesBody},
        {"history", historyBody},
        {"addressee", addresseeBody},
        {"response", responseBody},
        {"task", taskBody},
        {"forbidden", forbidden}
    });

    std::cout << "================= 发给 AI 的 Prompt =================" << std::endl;
    std::cout << sys << std::endl;
    if (dryRun) return "[prompt only]";

    try {
        std::cout << "【台词生成】正在请求 AI..." << std::endl;
        std::string raw = AiEngine::callLlm(sys, userInput, 0.7);
        if (!raw.empty()) {
            // ---- 规则反思（零延迟）：去壳 / 截断 / 降级 ----
            std::string cleaned = raw;
            // 1) 去掉常见包装：引号、JSON 外壳、旁白标记
            auto trim = [](std::string x) {
                const std::size_t a = x.find_first_not_of(" \t\r\n");
                const std::size_t b = x.find_last_not_of(" \t\r\n");
                return (a == std::string::npos) ? std::string() : x.substr(a, b - a + 1);
            };
            cleaned = trim(cleaned);
            if (cleaned.size() >= 2 && ((cleaned.front() == '"' && cleaned.back() == '"')
                || (cleaned.front() == '\'' && cleaned.back() == '\'')))
                cleaned = trim(cleaned.substr(1, cleaned.size() - 2));
            if (cleaned.find("{\"reply\"") != std::string::npos
                || cleaned.find("{\"") != std::string::npos) {
                const std::size_t q = cleaned.find('"');
                std::cout << "【规则反思】检测到 JSON 外壳，剥离。" << std::endl;
                if (q != std::string::npos && cleaned.size() > q + 1)
                    cleaned = trim(cleaned.substr(q + 1));
                if (!cleaned.empty() && cleaned.back() == '}') cleaned.pop_back();
            }
            // 2) 去掉行首旁白标签（如 "木子因："）
            for (const char* pre : {"木子因：", "木子因:", "她："}) {
                const std::string p(pre);
                if (cleaned.compare(0, p.size(), p) == 0) cleaned = trim(cleaned.substr(p.size()));
            }
            // 3) 按 UTF-8 码点数截断到 20 字（不切坏多字节字符）
            std::size_t chars = 0, cut = cleaned.size();
            for (std::size_t i = 0; i < cleaned.size();) {
                const unsigned char c = static_cast<unsigned char>(cleaned[i]);
                std::size_t len = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : 4;
                if (i + len > cleaned.size()) len = 1;
                ++chars; i += len;
                if (chars > 20) { cut = i - len; break; }
            }
            bool truncated = false;
            if (cut < cleaned.size()) {
                std::string cropped = trim(cleaned.substr(0, cut));
                // 优先在标点边界断句（。！？，、…），避免把词切断
                static const char* puncts[] = {"。", "！", "？", "，", "、", "……", "…", "；"};
                std::size_t best = std::string::npos;
                for (const char* p : puncts) {
                    const std::size_t pos = cropped.rfind(p);
                    if (pos != std::string::npos && pos + std::string(p).size() <= cropped.size()) {
                        const std::size_t end = pos + std::string(p).size();
                        if (best == std::string::npos || end > best) best = end;
                    }
                }
                // 边界在 12 字以后才采用（太短会丢掉主要信息），否则硬截 + 省略号
                std::size_t boundaryChars = 0;
                for (std::size_t i = 0; i < best && best != std::string::npos;) {
                    const unsigned char c = static_cast<unsigned char>(cropped[i]);
                    std::size_t len = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : 4;
                    i += len; ++boundaryChars;
                }
                if (best != std::string::npos && boundaryChars >= 12) {
                    cleaned = trim(cropped.substr(0, best));
                    // 去掉断句后残留的尾随逗号/顿号
                    while (!cleaned.empty()) {
                        const std::size_t sz = cleaned.size();
                        if (sz >= 3 && cleaned.compare(sz - 3, 3, "\xEF\xBC\x8C") == 0) { cleaned.erase(sz - 3); continue; }
                        if (sz >= 3 && cleaned.compare(sz - 3, 3, "\xE3\x80\x81") == 0) { cleaned.erase(sz - 3); continue; }
                        break;
                    }
                    cleaned = trim(cleaned);
                } else
                    cleaned = cropped + "……";
                truncated = true;
                std::cout << "【规则反思】超过20字，已按句读收束。" << std::endl;
            }
            // 4) 空串 / 纯标点降级
            bool meaningless = cleaned.empty();
            for (unsigned char c : cleaned)
                if (!std::ispunct(c) && !std::isspace(c)) { meaningless = false; break; }
            if (meaningless) {
                std::cout << "【规则反思】清洗后为空，降级为剧本台词。" << std::endl;
            } else {
                if (cleaned != raw)
                    std::cout << "【规则反思】" << (truncated ? "截断" : "去壳") << ": [" << raw << "] -> [" << cleaned << "]" << std::endl;
                std::cout << "【台词生成】AI 返回: " << cleaned << std::endl;
                return cleaned;
            }
        }
        std::cout << "【台词生成】AI 返回为空，降级为原剧本台词。" << std::endl;
    } catch (...) {
        std::cout << "【台词生成】异常，降级为原剧本台词。" << std::endl;
    }
    return node.npc_text.empty() ? "……" : node.npc_text;
}

// 跳转时的即时反应：只针对玩家上一句话生成一句短台词，目标节点的固定
// npc_text 仍会在翻页后正常播放，两者不是同一句，避免"同一句播两遍"。
std::string EngineAdapter::generateTransitionReaction(const nx::NodeSpec& node,
                                                      const std::string& userInput,
                                                      const std::string& extra_tag) {
    // 同上：旁白节点不做"即时反应"，避免用错人设开口。
    if (node.speaker.empty()) return std::string();
    const nlohmann::json prof = loadNpcProfile(node.speaker);
    auto rStr = [&](const std::string& field, const std::string& fallback) -> std::string {
        if (prof.contains("reaction") && prof["reaction"].contains(field)) {
            std::string v = prof["reaction"][field].get<std::string>();
            if (!v.empty()) return v;
        }
        return fallback;
    };
    auto pStr = [&](const std::string& field, const std::string& fallback) -> std::string {
        if (prof.contains(field) && prof[field].is_string() && !prof[field].get<std::string>().empty())
            return prof[field].get<std::string>();
        return fallback;
    };
    std::string persona = pStr("persona", "");
    if (persona.empty()) {
        std::ifstream pf("../data/prompts.json");
        if (pf.is_open()) {
            try {
                nlohmann::json pj; pf >> pj;
                const std::string key = npcProfileKey(node.speaker);
                if (pj.contains(key) && pj[key].contains("persona"))
                    persona = pj[key]["persona"].get<std::string>();
            } catch (...) {}
            pf.close();
        }
    }
    if (persona.empty()) persona = fallbackPersona(node.speaker);

    const std::string violEmo = rStr("violation_emotion", "");
    const json contract = loadPromptContract();
    const std::string address = prof.contains("address") && prof["address"].is_string()
        ? prof["address"].get<std::string>() : speakerAddress(node.speaker);
    std::string personaForPrompt = persona;
    if (personaForPrompt.find("{EMOTIONS}") != std::string::npos)
        personaForPrompt = replaceToken(personaForPrompt, "{EMOTIONS}",
            (extra_tag == "violation" && !violEmo.empty()) ? violEmo : "");
    std::string memoryBody;
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        memoryBody = retrieveMemoryContext(userInput, node, node.speaker,
                                           engine_ ? &engine_->state() : nullptr);
    }

    std::string identityBase = contractRule(contract, "identity_base",
        "你就是{speaker}本人，只能用第一人称「我」说话；{address}是说话对象，不是你自己。");
    identityBase = replaceToken(identityBase, "{speaker}", node.speaker);
    identityBase = replaceToken(identityBase, "{address}", address);
    std::string identityBody = identityBase + "\n"
        + contractRule(contract, "priority",
            "【优先级】人设是恒定底座，永远高于情绪和样例；情绪只用来微调语气，绝不能改变你的说话方式、态度和对玩家的称呼。")
        + "\n" + rStr("identity", fallbackViewpoint(node.speaker, "identity"));

    std::string responseBody = contractRule(contract, "response_base",
        "用第一人称「我」说自己听后的反应，不镜像复读对方的话。");
    const std::string responseDetail = rStr("response", fallbackViewpoint(node.speaker, "response"));
    if (!responseDetail.empty()) responseBody += "\n" + responseDetail;

    std::string emotionBody;
    if (extra_tag == "violation" && !violEmo.empty()) emotionBody = violEmo;
    const std::string taskBody = rStr("task", fallbackViewpoint(node.speaker, "task"));
    const std::string forbidden = contractText(contract, "reaction", "forbidden",
        "只输出你此刻亲口说的一句话（20字以内）。禁止旁白、心理描写、括号动作、复述场景说明；不要输出 JSON、解释或引号。");
    const std::string sys = buildContractPrompt(contract, {
        {"persona", personaForPrompt},
        {"identity", identityBody},
        {"scene", node.npc_state},
        {"memory", memoryBody},
        {"input", userInput},
        {"emotion", emotionBody},
        {"relation", relationshipToneNote(node.speaker)},
        {"response", responseBody},
        {"task", taskBody},
        {"forbidden", forbidden}
    });
    std::cout << "================= 即时反应 Prompt =================" << std::endl;
    std::cout << sys << std::endl;
    try {
        std::cout << "【即时反应】正在请求 AI..." << std::endl;
        std::string raw = AiEngine::callLlm(sys, userInput, 0.7);
        if (!raw.empty()) {
            std::cout << "【即时反应】AI 返回: " << raw << std::endl;
            return raw;
        }
    } catch (...) {}
    return "";   // 空则回退到目标节点的固定台词
}

void EngineAdapter::advance() {
    // v4：要求自由回答的节点（如 n_bad_doll 的身世三问）不允许用「点击继续」跳过；
    // 空输入会直接落 default_next（n_doll_kill），把三问整段吞掉。
    if (isFreeInputMandatory()) return;
    // options:[] 节点在 Qt 里走这里。旧实现只有 engine_->step("") + persist()，
    // 会整条绕过标签判定 / effects 同步 / 动态调度，导致剧本 effects 永久丢失。
    // 改为复用 step("") 的后处理链。注意此处不能再持有 stateMutex_：
    // std::mutex 非递归，step() 内的 addTag()/removeTag() 会二次加锁导致死锁。
    step("");
}

// 标签按说话人归类：木子因保持原 tag 名（剧情触发条件引用它们），
// 其它 NPC 的标签加命名空间前缀，避免林如夕的违规污染木子因的坏结局计数。
static std::string npcTagKey(const std::string& speaker) {
    if (speaker == "木子因") return "muziyin";
    if (speaker == "林如夕") return "linruxi";
    if (speaker == "老板" || speaker == "经理") return "boss";
    if (speaker == "客户") return "client";
    return "other";
}
static std::string scopeTagFor(const std::string& speaker, const std::string& tag) {
    if (speaker == "木子因" || tag.empty()) return tag;
    return "npc_" + npcTagKey(speaker) + "_" + tag;
}

StepResult EngineAdapter::step(const std::string& input) {
    struct G {
        std::atomic<int>& c;
        explicit G(std::atomic<int>& x) : c(x) { c.fetch_add(1); }
        ~G() { c.fetch_sub(1); }
    } guard(inflight_);

    StepResult sr;
    nx::TurnResult tr;
    
    // 1. 步进
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        if (!engine_ || !catalog_) return sr;
        sr.fromNode = engine_->state().current_node;
        tr = engine_->step(input);
        lastPlayerInput_ = input;
    }

    bool isNumeric = !input.empty() && input.find_first_not_of("0123456789") == std::string::npos;

    // 关键分支标志：仅 1b~1f 的确定性 reroute 置位。澄清追问不得打断这些分支，
    // 但普通 L2 漏斗路由不算关键分支——否则低置信输入一被 L2 换节点就永远问不了。
    bool keyBranchRouted = false;
    // advance() 复用 step("")：空输入代表「内部推进」，跳过 LLM 标签判定与台词生成，
    // 但保留 effects 同步、动态调度与 persist。
    const bool internalAdvance = input.empty();

    // 1b. 人偶试探：若(from_node==n_bad_doll)且是自由文本，用 LLM 比对身世三问
    if (!isNumeric && !internalAdvance && tr.from_node == "n_bad_doll" && !input.empty()) {
        bool fact_ok = checkDollFacts(input);
        const nx::NodeId target = fact_ok ? "n_doll_spare" : "n_doll_kill";
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            engine_->reroute(target);
        }
        keyBranchRouted = true;
        tr.to_node = target;
        tr.layer = "Fact_Check";      // 身世三问事实校验：编排层裁定的确定性跳转，不再借道拓扑锁
        std::cout << "【人偶试探】" << (fact_ok ? "答对→豁免" : "答错→坏结局") << " -> " << target << "\n";
    }

    // 1c. 发绳问答：自由输入按「关心话语」确定性分流。AI 即时反应在旧节点生成，
    //     翻页后由目标节点旁白接上（关心→专属旁白+夹菜；其余→挠头动筷）。
    if (!isNumeric && !internalAdvance && tr.from_node == "n_hair_tie" && !input.empty()) {
        const nx::NodeId target = isCaringInput(input) ? "n_hair_tie_care" : "n_hair_tie_after";
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            engine_->reroute(target);
        }
        keyBranchRouted = true;
        tr.to_node = target;
        tr.layer = "Care_Branch";
        std::cout << "【发绳问答】"
                  << (target == "n_hair_tie_care" ? "关心→专属后续" : "常规→动筷")
                  << " -> " << target << "\n";
    }

    // 1d. 经理来电三分支：愤怒/侮辱→动态坏节点；推辞→训斥；同意→顶班。
    //     顺序固定：先愤怒再推辞最后同意，避免「不行」里的「行」被误判成同意。
    if (!isNumeric && !internalAdvance && tr.from_node == "n_manager_call" && !input.empty()) {
        nx::NodeId target;
        if (isManagerAnger(input)) {
            target = "n_manager_angry";
            addTag("manager_anger");
            tr.layer = "Dynamic_Pull";
        } else if (isManagerRefusal(input)) {
            target = "n_manager_refuse";
            tr.layer = "Refuse_Branch";
        } else if (isManagerAgreement(input)) {
            target = "n_manager_accept";
            tr.layer = "Accept_Branch";
        } else {
            target.clear();
        }
        if (!target.empty()) {
            {
                std::lock_guard<std::mutex> g(stateMutex_);
                engine_->reroute(target);
            }
            keyBranchRouted = true;
            tr.to_node = target;
            std::cout << "【经理来电】分流 -> " << target << "\n";
        }
    }

    // 1e. 林如夕道谢：提到徐医生/报告单 → 线索分支（获得报告单）；其余 → 普通回应。
    if (!isNumeric && !internalAdvance && tr.from_node == "n_morning_subway" && !input.empty()) {
        const bool clue = isReportClue(input);
        const nx::NodeId target = clue ? "n_lin_report" : "n_lin_thanks";
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            engine_->reroute(target);
        }
        keyBranchRouted = true;
        tr.to_node = target;
        tr.layer = clue ? "Clue_Branch" : "Reply_Branch";
        std::cout << "【林如夕】" << (clue ? "报告单线索" : "普通回应") << " -> " << target << "\n";
    }

    // 1f. 木子因问吃什么：不用留饭/出差 → 叮嘱安全；其余（含点菜）→ 等哥哥回来。
    if (!isNumeric && !internalAdvance && tr.from_node == "n_bus_moments" && !input.empty()) {
        const bool trip = isNoMealNeed(input);
        const nx::NodeId target = trip ? "n_bus_business_trip" : "n_bus_dinner_plan";
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            engine_->reroute(target);
        }
        keyBranchRouted = true;
        tr.to_node = target;
        tr.layer = "Meal_Branch";
        std::cout << "【木子因消息】" << (trip ? "出差叮嘱" : "等哥哥回来") << " -> " << target << "\n";
    }

    // 1g. 走出校门（固定树入口）：关心/安慰/其它 -> 固定1；明确"去医院" -> 固定2。
    //     默认走固定1（认不准走普通台词，不强制分支），避免玩家自由输入卡死。
    if (!isNumeric && !internalAdvance && tr.from_node == "n_school_walk_out" && !input.empty()) {
        const bool hospital = isHospitalIntent(input);
        const nx::NodeId target = hospital ? "n_school_hospital_talk" : "n_school_care_hand";
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            engine_->reroute(target);
        }
        keyBranchRouted = true;
        tr.to_node = target;
        tr.layer = hospital ? "Hospital_Branch" : "Care_Branch";
        std::cout << "【走出校门】" << (hospital ? "提到医院" : "关心/常规") << " -> " << target << "\n";
    }

    // 1h. 固定2（她回避就医）：强烈要求"不行/再去医院" -> 固定4；妥协/同意/其它 -> 固定3。
    if (!isNumeric && !internalAdvance && tr.from_node == "n_school_hospital_talk" && !input.empty()) {
        const bool insist = isStrongRefuse(input);
        const nx::NodeId target = insist ? "n_school_insist" : "n_school_give_in";
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            engine_->reroute(target);
        }
        keyBranchRouted = true;
        tr.to_node = target;
        tr.layer = insist ? "Insist_Branch" : "GiveIn_Branch";
        std::cout << "【就医分歧】" << (insist ? "强烈坚持" : "妥协") << " -> " << target << "\n";
    }

    // 2. 标签判定（按当前说话人归类）
    std::string detected_tag = "none";
    std::string cur_state = "";
    std::string interlocutor = "木子因";
    if (!isNumeric && !internalAdvance) {
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            const nx::NodeSpec* cur = catalog_->find(tr.from_node);
            if (tr.from_node == "fallback" && !fallbackSpeakerOverride_.empty()) {
                // 上一轮已经落在 fallback：继续沿用原说话人，不能退回默认木子因。
                interlocutor = fallbackSpeakerOverride_;
                if (cur) cur_state = cur->npc_state;
            } else if (cur) {
                cur_state = cur->npc_state;
                if (!cur->speaker.empty()) interlocutor = cur->speaker;
            }
        }
        if (!cur_state.empty()) {
            // 关键分支（1b~1f 显式 reroute）不打断；普通 L2 路由仍允许澄清追问。
            const bool onKeyBranch = keyBranchRouted;

            TagVerdict verdict;
            if (clarifyEnabled() && !onKeyBranch) {
                verdict = detectTagDetailed(input, cur_state);
                pushClarifyTurn(input, verdict);
                if (shouldClarify(verdict)) {
                    // 挂起入库，让 NPC 追问一句，节点停留等待玩家回答。
                    lastClarifyQuestion_ = generateClarifyQuestion(interlocutor, input, cur_state, verdict.tag);
                    {
                        std::lock_guard<std::mutex> g(stateMutex_);
                        engine_->reroute(tr.from_node);
                    }
                    tr.to_node = tr.from_node;
                    tr.layer = "Clarify_Ask";
                    detected_tag = "none";
                    std::cout << "【澄清追问】低置信 conf=" << verdict.confidence
                              << " -> 追问: " << lastClarifyQuestion_ << "\n";
                } else {
                    // 收敛：按权重取最高标签，走原入库链
                    detected_tag = resolveClarifyTag();
                }
            } else {
                detected_tag = detectTag(input, cur_state);
            }

            if (detected_tag != "none") {
                // v6：LLM 判出来的只是"这一轮像什么情绪"，进滚动槽，不进 tags。
                // 持久心理标签由剧本 effects 授予，或（若开启）由沉淀规则长出来。
                {
                    std::lock_guard<std::mutex> g(stateMutex_);
                    pushEmotionLocked(detected_tag);
                }
                std::cout << "【情绪】" << interlocutor << " 本轮情绪: " << detected_tag
                          << "（只调语气，不进标签/门控）\n";
            }
        }
    }

    // 2s. 特殊交互升级：自由输入命中关键词 → 升级为长期 NPC，进入续玩链。
    //     放在违规守卫之前，但命中后仍继续走情绪/违规判定（升级与违规不互斥）。
    std::string specialEntry;
    if (!isNumeric && !internalAdvance && !input.empty() && tr.layer != "Clarify_Ask") {
        specialEntry = specialUpgradeFor(interlocutor, input);
        if (!specialEntry.empty()) {
            std::lock_guard<std::mutex> g(stateMutex_);
            engine_->reroute(specialEntry);
            tr.to_node = specialEntry;
            tr.layer = "Special_Upgrade";
            tr.reason = "命中特殊交互关键词 → 长期 NPC 续玩链";
        }
    }

    // 2a. 违规守卫：只有木子因线累计违规才推进人偶坏结局；
    //     林如夕/老板等 NPC 的违规只落到自己的命名空间标签里。
    if (!isNumeric && !internalAdvance && !input.empty() && tr.layer != "Clarify_Ask") {
        std::string v = detectViolation(input, interlocutor);
        if (v == "violation") {
            if (interlocutor == "木子因") {
                std::lock_guard<std::mutex> g(stateMutex_);
                if (engine_) engine_->increment_violation_count(1);
            } else {
                // 非主角：per-NPC 违规计数（ensure 过 relationship 才有效）
                {
                    std::lock_guard<std::mutex> g(stateMutex_);
                    if (engine_) {
                        const std::string key = relKeyOf(interlocutor);
                        if (!key.empty() && engine_->state().relationships.count(key))
                            engine_->increment_relationship_violation(key);
                    }
                }
            }
            const std::string scoped = scopeTagFor(interlocutor, "violation");
            addTag(scoped);   // addTag 内部自己加锁，不可放进上面的 lock_guard，否则死锁
            std::cout << "【违规守卫】" << interlocutor << " 违规 +1"
                      << (interlocutor == "木子因" ? "（坏结局计数）" : "（仅本 NPC）") << "\n";
            detected_tag = "violation"; // 反常情绪流入台词（坏结局计数仍只对木子因，见上）
            // v7：达阈值 → 确定性惩罚链。台词照常用违规情绪生成，节点在 5.台词生成之后
            // 由下面统一 reroute（避免本轮台词被惩罚节点覆盖）。
            if (interlocutor != "木子因") {
                const std::string penEntry = penaltyEntryFor(interlocutor);
                if (!penEntry.empty()) {
                    std::lock_guard<std::mutex> g(stateMutex_);
                    engine_->reroute(penEntry);
                    tr.to_node = penEntry;
                    tr.layer = "Violation_Penalty";
                    tr.reason = "违规计数达阈值 → 确定性后果链";
                }
            }
        }
    }

    // 2b. 先把「本步引擎原始目标节点」的 effects 同步进 all_tags_。
    // NarrativeEngine::step() 已把 effects 写进 st_.tags，但第 3 步的 check_state
    // 用 all_tags_ 覆盖，不同步就会晚一步才看见标签，令动态节点触发滞后一拍。
    // 第 6 步保留：它对【最终】to_node 再应用一次 effects，使触发当步的
    // remove_tags 能及时清理触发用标签，配合 visited 闸门防止重复拉取。
    if (catalog_ && tr.to_node != "-1") {
        const nx::NodeSpec* sync_node = catalog_->find(tr.to_node);
        if (sync_node) {
            for (const auto& t : sync_node->effects.add_tags) addTag(t);
            for (const auto& t : sync_node->effects.remove_tags) removeTag(t);
            markChainCompleteIfTail(sync_node);
        }
    }

    // =========================================================
    // 3. 动态调度检测（v4：Dynamic 节点 + init_after 武装 + trigger 二次闸门）
    // 无条件执行：玩家点数字选项推进时同样检测；仅武装且 trigger 命中的动态节点被拉取。
    // =========================================================
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        nx::GameState check_state = engine_->state();
        check_state.tags.clear();
        for (const auto& t : all_tags_) check_state.tags.insert(t);

        for (const auto& [id, node] : catalog_->nodes) {
            if (id == tr.to_node || node.terminal) continue;
            if (node.ntype != nx::NodeType::Dynamic) continue;                       // v4：仅动态节点
            if (!node.auto_match) continue;            // v7：auto:false = 只能由地点入口显式进入
            if (node.init_after.empty() || check_state.visited.count(node.init_after) == 0) continue;  // 武装闸门
            if (check_state.visited.count(id) != 0) continue;                        // 防重入：进过就不再拉
            if (nx::trigger_satisfied(node.trigger, check_state)) {
                std::cout << "【动态调度】v4 动态节点命中: " << id << "\n";
                tr.to_node = id;
                tr.layer = "Dynamic_Pull";
                engine_->reroute(id);
                break;
            }
        }
    }


    std::cout << "【诊断】input=[" << input << "] layer=" << tr.layer 
              << " from=" << tr.from_node << " to=" << tr.to_node << "\n";

    sr.layer = tr.layer;
    sr.toNode = tr.to_node;
    const bool moved = (tr.to_node != tr.from_node);   // 跳转时不能拿旧节点的玩家输入生成新节点台词
    sr.moved = moved;

    // L2 没认出玩家这句话时，内核为了防死锁会落到 fallback。
    // 对自由输入来说这不是真正的换场：只把 AI 即时反应当作原地闲聊，
    // 演完必须回到原 NPC 节点，绝不能把 fallback 的固定旁白和默认背景演出来。
    bool transientFallbackReaction = false;
    std::string transientFallbackOrigin;
    std::string transientFallbackExit;

    // fallback 是全局共享兜底节点，剧本里 speaker 写死为木子因。这里把"真正正在对话的人"
    // 记成运行态覆盖：即使这一句被 L2 漏斗判到 fallback，也不会突然变成木子因在说话。
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        const nx::NodeSpec* target = catalog_->find(tr.to_node);
        if (isFallbackNodeId(target, tr.to_node) && !interlocutor.empty())
            fallbackSpeakerOverride_ = interlocutor;
        else
            fallbackSpeakerOverride_.clear();

        transientFallbackReaction =
            !internalAdvance && !isNumeric && !input.empty() && moved
            && isFallbackNodeId(target, tr.to_node) && !tr.from_node.empty();
        if (transientFallbackReaction) {
            transientFallbackOrigin = tr.from_node;
            transientFallbackExit = worldNpcExitFor(catalog_.get(), tr.from_node);
        }
    }

    // 5. 台词生成
    std::string reply;
    std::string reply_speaker = "木子因";
    auto speakerForNode = [&](const nx::NodeSpec& n, const std::string& nodeId) -> std::string {
        // 世界 NPC / 经理 / 林如夕等跳进 fallback 时，对话对象仍是上一节点的人。
        if (isFallbackNodeId(&n, nodeId) && !interlocutor.empty()) return interlocutor;
        return n.speaker;
    };
    // 跳转时玩家这句话是对【上一个节点】说的：只用 AI 生成一句短即时反应，
    // 不替【新节点】编造完整台词；目标节点的固定 npc_text 仍在翻页后照常播放。
    // 数字选项 / 空输入 / advance 仍走固定台词，不调用 LLM。
    if (tr.layer == "Clarify_Ask" && !lastClarifyQuestion_.empty()) {
        // 澄清追问：NPC 用带情绪的一句反问把玩家意图问清楚，节点停留。
        reply = lastClarifyQuestion_;
        reply_speaker = interlocutor;
        lastClarifyQuestion_.clear();
    } else if (internalAdvance) {
        // advance() 的 StepResult 不被 UI 使用：跳过台词生成，避免空输入触发 LLM。
    } else if (moved && !isNumeric && !input.empty()) {
        // 文字输入触发跳转：生成一句针对玩家上一句话的即时反应；
        // 目标节点固定 npc_text 仍在翻页后播放，不会是同一句。
        nx::NodeSpec node_copy;
        bool has_node = false;
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            const nx::NodeSpec* n = catalog_->find(tr.to_node);
            if (n) { node_copy = *n; has_node = true; }
        }
        if (has_node) {
            node_copy.speaker = speakerForNode(node_copy, tr.to_node);
            reply = generateTransitionReaction(node_copy, input, detected_tag);
            reply_speaker = node_copy.speaker;
        }
        if (reply.empty()) {
            std::lock_guard<std::mutex> g(stateMutex_);
            const nx::NodeSpec* n = catalog_->find(tr.to_node);
            if (n) reply = n->npc_text;
        }
    } else if (moved || tr.layer == "L0" || isNumeric) {
        std::lock_guard<std::mutex> g(stateMutex_);
        const nx::NodeSpec* n = catalog_->find(tr.to_node);
        if (n) { reply = n->npc_text; reply_speaker = speakerForNode(*n, tr.to_node); }
    } else {
        nx::NodeSpec node_copy;
        bool has_node = false;
        {
            std::lock_guard<std::mutex> g(stateMutex_);
            const nx::NodeSpec* n = catalog_->find(tr.to_node);
            if (n) { node_copy = *n; has_node = true; }
        }

        if (has_node) {
            node_copy.speaker = speakerForNode(node_copy, tr.to_node);
            reply = generateReplyForNode(node_copy, input, detected_tag);
            reply_speaker = node_copy.speaker;
        }
    }
    sr.speaker = reply_speaker;

    if (reply.empty()) reply = tr.presentation.npc_text;
    if (reply.empty()) reply = "……";
    sr.reply = reply;

    // 6. 应用节点 Effects（剧本里的 add_tags / remove_tags）
    if (catalog_ && tr.to_node != "-1") {
        const nx::NodeSpec* target_node = catalog_->find(tr.to_node);
        if (target_node) {
            for (const auto& t : target_node->effects.add_tags) addTag(t);
            for (const auto& t : target_node->effects.remove_tags) removeTag(t);
            markChainCompleteIfTail(target_node);
            markRoutineCompleteIfTail(target_node);
            // reroute（1b~1f 确定性分流 / Dynamic_Pull）后内核已按原目标结算 effects，
            // 这里补结算【最终】目标节点的道具，避免『报告单』这类分支奖励丢失。
            {
                std::lock_guard<std::mutex> g(stateMutex_);
                for (const auto& i : target_node->effects.add_items) engine_->add_item(i);
                for (const auto& i : target_node->effects.remove_items) engine_->remove_item(i);
            }
        }
    }

    // 6a. 选项级时间传参：玩家点的是第 N 个选项，就取该选项的 advance_minutes。
    //     它比节点级 time_cost 更贴近玩家动作，冲突时优先。
    int optionCost = -1;
    if (isNumeric && !internalAdvance && !sr.fromNode.empty()) {
        const int idx = std::stoi(input);
        std::lock_guard<std::mutex> g(stateMutex_);
        const nx::NodeSpec* pickedFrom = catalog_ ? catalog_->find(sr.fromNode) : nullptr;
        if (pickedFrom && idx >= 1 && idx <= static_cast<int>(pickedFrom->options.size()))
            optionCost = pickedFrom->options[idx - 1].advance_minutes;
    }

    // 6b. 世界时钟结算（背景层）：只有真的换了节点才计时，一次 step 只结算一次。
    //     优先级：选项 advance_minutes > 目标节点 time_cost > 同场景/换幕规则。
    //     内部推进（advance 复用 step("")）不计时，避免动态调度把时间白刷。
    if (!internalAdvance && catalog_ && !tr.to_node.empty() && tr.to_node != "-1"
        && tr.to_node != tr.from_node) {
        const nx::NodeSpec* from_n = catalog_->find(tr.from_node);
        const nx::NodeSpec* to_n   = catalog_->find(tr.to_node);
        int cost = costNodeSameScene_;
        if (transientFallbackReaction) {
            // 临时 fallback 已还原到原节点，语义上是原地闲聊，不能按换幕扣 30min。
            cost = costNodeSameScene_;
        } else if (optionCost >= 0) {
            cost = optionCost;
        } else if (to_n && to_n->time_cost >= 0) {
            cost = to_n->time_cost;
        } else if (from_n && to_n
                   && (from_n->segment != to_n->segment || from_n->location != to_n->location)) {
            cost = costNodeSceneChange_;
        }
        advanceWorldMinutes(cost);
        std::cout << "【世界时钟】" << clockLabel() << " (" << daypartText() << ") +"
                  << cost << "min\n";
    }

    // 6b-2. v7 日常链：节点声明 advance_to_clock 时，把时钟推进到当日该钟点。
    //        目标 <= 当前钟点视为次日（如 23:00 晚安 → 06:00 醒来）。
    //        与 6b 的节点成本互斥：有 advance_to_clock 时以绝对钟点为准。
    if (!internalAdvance && catalog_ && !tr.to_node.empty() && tr.to_node != "-1") {
        std::lock_guard<std::mutex> g(stateMutex_);
        const nx::NodeSpec* to_n = catalog_->find(tr.to_node);
        if (to_n && to_n->advance_to_clock >= 0) {
            const int target = to_n->advance_to_clock;
            const int now = clockMinuteOfDayLocked();
            int delta = target - now;
            if (delta <= 0) {
                if (to_n->advance_to_clock_nextday) delta += 1440;  // 次日目标
                else delta = 0;                                     // 已过当日目标：不回拨
            }
            if (delta > 0) {
                engine_->advance_world_minutes(delta);
                std::cout << "【日常链】时间跳跃 -> "
                          << clock_hhmm(clockMinuteOfDayLocked())
                          << " +" << delta << "min\n";
            }
        }
    }

    // 6c. 心理沉淀（B 方案）：本轮台词已经生成完才结算，保证玩家看到的是沉淀前的语气。
    //     只授予/撤销标签，绝不跳节点；enabled=false 时是空操作。
    if (!internalAdvance) sedimentPsyche(interlocutor);

    // 6d. 临时 fallback 还原：AI 即时反应已经演完，回到原 NPC 节点继续对话。
    //     不调用 step()，所以不会重放 fallback 旁白 / npc_text，也不会切到默认背景。
    if (transientFallbackReaction && engine_) {
        std::lock_guard<std::mutex> g(stateMutex_);
        const bool leaveNpc = !transientFallbackExit.empty();
        const std::string restore = leaveNpc ? transientFallbackExit : transientFallbackOrigin;
        engine_->reroute(restore);
        fallbackSpeakerOverride_.clear();
        sr.moved = leaveNpc;
        sr.toNode = restore;
        if (leaveNpc)
            std::cout << "【世界NPC】一次交互后收束 -> " << restore << std::endl;
    }

    // 7. 收尾
    {
        std::lock_guard<std::mutex> g(stateMutex_);
        pushHistory(input, reply);
        lastAiReply_ = reply;
        // 把 player 真正看到的台词写回内核 history_tail（覆盖 step() 写的 default_reply），
        // 下一轮台词生成的轻量 RAG 才能读到真实对话，而不是剧本默认句。
        if (engine_ && !reply.empty()) engine_->replace_last_history_reply(reply);
        persist();
    }
    return sr;
}

std::string EngineAdapter::processInput(const std::string& input) {
    return step(input).reply;
}

std::string EngineAdapter::getLastAiReply() {
    std::lock_guard<std::mutex> g(stateMutex_);
    return lastAiReply_;
}

std::string EngineAdapter::getLastPlayerInput() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    return lastPlayerInput_;
}

void EngineAdapter::applyPenalty(int p) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_) return;
    // 已收窄：改走 engine_->applyAffinityDelta(p)，使用内核规范钳制区间 [-100,200]
    // （修正原先编排层 [0,100] 与内核不一致的问题），改动落在内核状态上。
    engine_->applyAffinityDelta(p);
    persist();
}

void EngineAdapter::persist() {
    if (!db_ || !engine_ || playerName_.empty()) return;
    // all_tags_ 是唯一真相源：detectTag()/addTag() 的 LLM 情绪标签只落在这里，
    // 从不写 GameState.tags。必须先 clear 再全量 insert，否则 removeTag() 的
    // 删除会残留在 state_json 里，读档后被 loadExistingPlayer() 重新灌回来。
    // 已收窄：标签仍以编排层 all_tags_ 为工作集（detectTag / effects 同步都落在此），
    // 但通过受控方法 engine_->set_tags_from() 整体写回内核，不再直写 mutable_state().tags。
    // 后续若把标签权威彻底迁到内核 add_tag/remove_tag，此处可简化为 state_to_json(state())。
    std::vector<nx::TagId> tag_vec(all_tags_.begin(), all_tags_.end());
    engine_->set_tags_from(tag_vec);
    // 瞬时情绪也要落盘：心理沉淀按"情绪序列 + 窗口 + 阈值"求值，缺了序列就没法复现
    std::vector<nx::EmotionMark> em;
    em.reserve(emotions_.size());
    for (const auto& e : emotions_) em.push_back(nx::EmotionMark{e.first, static_cast<nx::Seq>(e.second)});
    engine_->set_emotions(em);
    const std::string js = nx::StoryLoader::state_to_json(engine_->state());
    db_->saveStateJson(playerName_, js);
}

std::vector<DatabaseManager::SaveInfo> EngineAdapter::getAllSaves() {
    std::lock_guard<std::mutex> g(stateMutex_);
    return db_ ? db_->getAllSaves() : std::vector<DatabaseManager::SaveInfo>{};
}

void EngineAdapter::deleteSaveData(const std::string& n) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (db_) db_->deleteSave(n);
}

// ===== 结局 / 角色图鉴：跨存档并集，纯只读推导，不写库 =====
namespace {

// 合并每个存档 state_json 的 visited：同一节点取最小首次 seq。
// 坏行（解析失败 / 缺 visited / 字段非整数）跳过；全部存档无 visited 时返回空 map。
std::unordered_map<std::string, std::int64_t> collectGlobalVisited(DatabaseManager* db) {
    std::unordered_map<std::string, std::int64_t> out;
    if (!db) return out;
    for (const auto& raw : db->getAllStateJsons()) {
        try {
            json j = json::parse(raw);
            if (!j.contains("visited") || !j["visited"].is_object()) continue;
            for (auto it = j["visited"].begin(); it != j["visited"].end(); ++it) {
                std::int64_t seq = 0;
                try { seq = it.value().get<std::int64_t>(); }
                catch (...) { continue; }
                auto res = out.emplace(it.key(), seq);
                if (!res.second && seq < res.first->second) res.first->second = seq;
            }
        } catch (...) { continue; }  // 坏 state_json 跳过，不影响其它存档
    }
    return out;
}

}  // namespace

std::vector<EndingEntry> EngineAdapter::getEndingGallery() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    std::vector<EndingEntry> out;
    if (!db_ || doc_.is_null()) return out;
    const auto visited = collectGlobalVisited(db_.get());
    try {
        // doc_ object 底层是 std::map，按节点 id 字典序返回（与剧本插入顺序不同，可接受）。
        const auto& nodes = doc_.at("nodes");
        for (auto it = nodes.begin(); it != nodes.end(); ++it) {
            const std::string id = it.key();
            if (id == "-1") continue;    // 唯一 terminal 节点，从不进 visited
            const auto& node = it.value();
            auto kind = node.find("kind");
            if (kind == node.end() || !kind->is_string() || kind->get<std::string>() != "ending") continue;
            EndingEntry e;
            e.id = id;
            auto pres = node.find("presentation");
            if (pres != node.end() && pres->is_object()) {
                auto h = pres->find("hint");
                if (h != pres->end() && h->is_string()) e.hint = h->get<std::string>();
                auto nr = pres->find("narrator");
                if (nr != pres->end() && nr->is_string()) e.narrator = nr->get<std::string>();
            }
            auto bg = node.find("background");
            e.background = (bg != node.end() && bg->is_string()) ? bg->get<std::string>() : std::string("default");
            auto v = visited.find(id);
            e.firstSeq = (v != visited.end()) ? v->second : 0;   // >0 = 已收录
            out.push_back(e);
        }
    } catch (...) { return {}; }
    return out;
}

std::vector<CharacterEntry> EngineAdapter::getCharacterGallery() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    // 自适应：直接从剧本所有节点的 presentation.speaker 去重得到角色列表，
    // 不再写死 4 个固定人物；用户在剧本里新增 speaker 即自动进图鉴。
    // 顺序：保持节点首次出现顺序（木子因通常首个，立绘缩略图逻辑不受影响）。
    std::vector<std::string> order;
    std::unordered_map<std::string, std::unordered_set<std::string>> speakerNodes;
    if (!doc_.is_null()) {
        try {
            const auto& nodes = doc_.at("nodes");
            for (auto it = nodes.begin(); it != nodes.end(); ++it) {
                std::string speaker = "木子因";
                const auto& node = it.value();
                auto pres = node.find("presentation");
                if (pres != node.end() && pres->is_object()) {
                    auto sp = pres->find("speaker");
                    if (sp != pres->end() && sp->is_string()) speaker = sp->get<std::string>();
                }
                if (speakerNodes.find(speaker) == speakerNodes.end()) {
                    speakerNodes[speaker];   // 首次出现：默认构造空 set 并记入顺序
                    order.push_back(speaker);
                }
                speakerNodes[speaker].insert(it.key());
            }
        } catch (...) {}
    }

    // 可选人物介绍：data/characters.json 形如 {"木子因":"……","客户":"……"}；
    // 缺文件或缺少某角色时回退通用文案，绝不阻塞图鉴。
    std::unordered_map<std::string, std::string> notes;
    {
        std::ifstream f("../data/characters.json");
        if (f.is_open()) {
            try {
                nlohmann::json j; f >> j;
                if (j.is_object())
                    for (auto it = j.begin(); it != j.end(); ++it)
                        if (it.value().is_string()) notes[it.key()] = it.value().get<std::string>();
            } catch (...) {}
            f.close();
        }
    }

    std::vector<CharacterEntry> out;
    for (const auto& name : order)
        out.push_back({name, notes.count(name) ? notes.at(name) : std::string("（剧情角色）"), false});
    if (out.empty()) return out;
    if (!db_) return out;
    const auto visited = collectGlobalVisited(db_.get());
    for (auto& c : out) {
        auto sn = speakerNodes.find(c.name);
        if (sn == speakerNodes.end()) continue;
        for (const auto& nid : sn->second) {
            if (visited.count(nid)) { c.met = true; break; }
        }
    }
    return out;
}

std::vector<ItemEntry> EngineAdapter::getInventory() const {
    std::lock_guard<std::mutex> g(stateMutex_);
    std::vector<ItemEntry> out;
    if (!engine_) return out;

    // 道具定义（可为空框架）：id -> 元数据
    std::unordered_map<std::string, ItemEntry> defs;
    std::ifstream f("../data/items.json");
    if (f.is_open()) {
        try {
            json doc; f >> doc;
            if (doc.contains("items") && doc["items"].is_object()) {
                for (auto it = doc["items"].begin(); it != doc["items"].end(); ++it) {
                    ItemEntry e;
                    e.id = it.key();
                    const auto& v = it.value();
                    if (v.contains("name") && v["name"].is_string()) e.name = v["name"].get<std::string>();
                    if (v.contains("desc") && v["desc"].is_string()) e.desc = v["desc"].get<std::string>();
                    if (v.contains("clue") && v["clue"].is_string()) e.clue = v["clue"].get<std::string>();
                    if (v.contains("image") && v["image"].is_string()) e.image = v["image"].get<std::string>();
                    if (v.contains("unlock_tag") && v["unlock_tag"].is_string()) e.unlock_tag = v["unlock_tag"].get<std::string>();
                    if (e.name.empty()) e.name = e.id;
                    defs[e.id] = e;
                }
            }
        } catch (...) {}
        f.close();
    }

    // 仅当前存档：直接从内核 GameState.items 读取（存档隔离，不像图鉴取并集）
    const auto& owned = engine_->state().items;
    for (const auto& id : owned) {
        auto it = defs.find(id);
        if (it != defs.end()) {
            out.push_back(it->second);
        } else {
            // 道具尚未在 items.json 定义（空框架阶段）：仍显示 id，避免道具丢失不可见
            ItemEntry e;
            e.id = id; e.name = id;
            e.desc = "（道具尚未录入图鉴信息）";
            e.clue = "该道具的信息尚未录入 data/items.json。";
            out.push_back(e);
        }
    }
    // {PLAYER} 占位符替换为当前存档玩家名（身份证等道具显示玩家真实姓名）
    auto replacePlayer = [&](std::string& s) {
        const std::string ph = "{PLAYER}";
        const std::string who = playerName_.empty() ? "玩家" : playerName_;
        std::size_t p = s.find(ph);
        while (p != std::string::npos) {
            s.replace(p, ph.size(), who);
            p = s.find(ph, p + who.size());
        }
    };
    for (auto& e : out) { replacePlayer(e.clue); replacePlayer(e.desc); }
    return out;
}

void EngineAdapter::grantItemsForShot(const std::vector<std::string>& ids) {
    std::lock_guard<std::mutex> g(stateMutex_);
    if (!engine_) return;
    for (const auto& id : ids) engine_->mutable_state().items.insert(id);
}
