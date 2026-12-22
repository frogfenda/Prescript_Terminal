/*
【模块职责】特殊指令链条库（schema 3）与 NVS 活跃进度管理。
【持久化边界】
- 链条与步骤定义存于外挂 NAND FAT 的 specials.json（schema 3，与导出/导入共用同一格式）；
- 当前活跃链条运行进度（active_chain_id / next_step_id / miss_count）存于内部 NVS（命名空间 spc_state），
  按语言独立存放（键 zh / en），绝不写入 specials.json，也不受 LittleFS uploadfs 覆盖影响。
【线程约束】仅启动或 Arduino 主循环串行调用。
*/
#include "sys/resources/sys_ordinary_prescripts.h"
#include "sys/resources/sys_specials.h"
#include "sys/sys_constants.h"
#include "sys/sys_psram_json.h"
#include "hal/hal_fat_storage.h"
#include <Preferences.h>
#include <algorithm>
#include <cstring>

SysSpecials sysSpecials;

namespace
{
    constexpr char kNvsNamespace[] = "spc_state";
    constexpr uint32_t kNvsMagic = 0x53504333UL; // "SPC3"
    constexpr size_t kChainNameMaxBytes = 64;
    constexpr size_t kChainCodeMaxBytes = 32;

    struct NvsSpecialStateBlob
    {
        uint32_t magic = kNvsMagic;
        uint8_t active_chain[16] = {};
        uint8_t next_step[16] = {};
        uint16_t miss_count = 0;
        uint16_t reserved = 0;
    };
    static_assert(sizeof(NvsSpecialStateBlob) == 40, "NVS 特殊链条进度结构体大小发生变化");

    struct SpecialLibrary
    {
        PrescriptId id;
        uint32_t revision = 0;
        SysPsramVector<SpecialChain> chains;
    };

    SpecialLibrary s_library;
    SpecialActiveState s_state;
    uint32_t s_state_revision = 0;
    bool s_loaded = false;
    bool s_ready = false;

    const char *NvsKey(SystemLang_t lang)
    {
        return lang == LANG_ZH ? "zh" : "en";
    }

    bool ValidateSingleLineText(const char *text, size_t min_bytes, size_t max_bytes)
    {
        if (!text)
            return min_bytes == 0;
        const size_t len = strlen(text);
        if (len < min_bytes || len > max_bytes)
            return false;
        bool has_visible = false;
        for (size_t i = 0; i < len; ++i)
        {
            const uint8_t c = static_cast<uint8_t>(text[i]);
            if (c < 0x20 || c == 0x7F)
                return false;
            if (c != ' ')
                has_visible = true;
        }
        return min_bytes == 0 || has_visible;
    }

    bool MatchesChain(const SpecialChain &chain, const String &query)
    {
        PrescriptId parsed;
        if (parsed.parse(query.c_str()) && parsed == chain.id)
            return true;
        return !chain.code.isEmpty() && chain.code == query;
    }

    int FindStepIndex(const SpecialChain &chain, const PrescriptId &step_id)
    {
        if (step_id.empty())
            return -1;
        for (size_t i = 0; i < chain.steps.size(); ++i)
        {
            if (chain.steps[i].id == step_id)
                return static_cast<int>(i);
        }
        return -1;
    }

    SpecialChain *FindChainMut(const PrescriptId &chain_id)
    {
        for (auto &chain : s_library.chains)
            if (chain.id == chain_id)
                return &chain;
        return nullptr;
    }

    bool CodeTakenByOther(const char *code, const PrescriptId *ignore_chain_id)
    {
        if (!code || !*code)
            return false;
        for (const auto &c : s_library.chains)
        {
            if (ignore_chain_id && c.id == *ignore_chain_id)
                continue;
            if (!c.code.isEmpty() && strcmp(c.code.c_str(), code) == 0)
                return true;
        }
        return false;
    }

    bool SaveNvsState(SystemLang_t lang, const SpecialActiveState &state)
    {
        Preferences prefs;
        if (!prefs.begin(kNvsNamespace, false))
            return false;
        NvsSpecialStateBlob blob;
        blob.magic = kNvsMagic;
        memcpy(blob.active_chain, state.active_chain.bytes, sizeof(blob.active_chain));
        memcpy(blob.next_step, state.next_step.bytes, sizeof(blob.next_step));
        blob.miss_count = state.miss_count;
        blob.reserved = 0;
        const size_t written = prefs.putBytes(NvsKey(lang), &blob, sizeof(blob));
        prefs.end();
        return written == sizeof(blob);
    }

    void LoadNvsState(SystemLang_t lang)
    {
        s_state = SpecialActiveState{};
        Preferences prefs;
        if (!prefs.begin(kNvsNamespace, true))
            return;
        NvsSpecialStateBlob blob;
        const size_t len = prefs.getBytesLength(NvsKey(lang));
        const bool ok = (len == sizeof(blob)) &&
                        (prefs.getBytes(NvsKey(lang), &blob, sizeof(blob)) == sizeof(blob)) &&
                        (blob.magic == kNvsMagic);
        prefs.end();
        if (!ok)
            return;

        SpecialActiveState loaded;
        memcpy(loaded.active_chain.bytes, blob.active_chain, sizeof(loaded.active_chain.bytes));
        memcpy(loaded.next_step.bytes, blob.next_step, sizeof(loaded.next_step.bytes));
        loaded.miss_count = blob.miss_count > 10000 ? 10000 : blob.miss_count;

        if (loaded.active_chain.empty())
            return;

        // 核对库中仍存在该活跃链条及待执行步骤；若外挂 FAT 被离线替换导致找不到，温和归空闲。
        const SpecialChain *chain = FindChainMut(loaded.active_chain);
        if (!chain || FindStepIndex(*chain, loaded.next_step) < 0)
        {
            Serial.println("[特殊指令] NVS 中旧活跃进度与当前链条不匹配，已自动归空闲态。");
            (void)SaveNvsState(lang, SpecialActiveState{});
            return;
        }
        s_state = loaded;
    }

    bool ParseV3(const JsonDocument &doc, SystemLang_t lang, SpecialLibrary &out)
    {
        if (doc.overflowed() || !TerminalLang::Accepts(lang) ||
            !doc["schema_version"].is<unsigned>() || doc["schema_version"].as<unsigned>() != 3 ||
            !doc["revision"].is<uint32_t>() ||
            strcmp(doc["lang"] | "", TerminalLang::Code(lang)) != 0 ||
            strcmp(doc["kind"] | "", "special") != 0 ||
            !doc["chains"].is<JsonArrayConst>())
            return false;

        SpecialLibrary next;
        if (!next.id.parse(doc["library_id"] | ""))
            return false;
        next.revision = doc["revision"].as<uint32_t>();

        SysPsramVector<PrescriptId> chain_ids;
        SysPsramTextList codes;
        for (JsonVariantConst value : doc["chains"].as<JsonArrayConst>())
        {
            if (!value.is<JsonObjectConst>() || next.chains.size() >= PrescriptConst::MAX_CHAR_CHAINS)
                return false;
            JsonObjectConst obj = value.as<JsonObjectConst>();
            SpecialChain chain;
            if (!chain.id.parse(obj["id"] | "") ||
                std::find(chain_ids.begin(), chain_ids.end(), chain.id) != chain_ids.end())
                return false;
            chain_ids.push_back(chain.id);

            if (!obj["name"].is<const char *>())
                return false;
            const char *name = obj["name"].as<const char *>();
            if (!ValidateSingleLineText(name, 1, kChainNameMaxBytes) || !chain.name.assign(name))
                return false;

            if (!obj["code"].isNull())
            {
                if (!obj["code"].is<const char *>())
                    return false;
                const char *code = obj["code"].as<const char *>();
                if (code[0] != '\0')
                {
                    if (!ValidateSingleLineText(code, 1, kChainCodeMaxBytes) || !chain.code.assign(code))
                        return false;
                    for (const auto &existing : codes)
                        if (existing == chain.code)
                            return false;
                    codes.push_back(chain.code);
                }
            }

            if (!obj["first_bp"].is<uint16_t>() || obj["first_bp"].as<unsigned>() > 10000 ||
                !obj["increment_bp"].is<uint16_t>() || obj["increment_bp"].as<unsigned>() > 10000)
                return false;
            chain.first_bp = obj["first_bp"].as<uint16_t>();
            chain.increment_bp = obj["increment_bp"].as<uint16_t>();

            if (!obj["enabled"].isNull() && !obj["enabled"].is<bool>())
                return false;
            chain.enabled = obj["enabled"] | true;

            if (!obj["steps"].is<JsonArrayConst>())
                return false;
            for (JsonVariantConst step_val : obj["steps"].as<JsonArrayConst>())
            {
                if (!step_val.is<JsonObjectConst>() || chain.steps.size() >= PrescriptConst::MAX_CHAIN_STEPS)
                    return false;
                PrescriptContent step;
                if (!SysPrescript::Decode(step_val.as<JsonObjectConst>(), step))
                    return false;
                for (const auto &existing : chain.steps)
                    if (existing.id == step.id)
                        return false;
                chain.steps.push_back(std::move(step));
            }
            next.chains.push_back(std::move(chain));
        }

        out = std::move(next);
        return true;
    }

    bool EncodeV3(const SpecialLibrary &lib, SystemLang_t lang, uint32_t revision, JsonDocument &out)
    {
        out.clear();
        out["schema_version"] = 3;
        out["library_id"] = lib.id.string();
        out["kind"] = "special";
        out["lang"] = TerminalLang::Code(lang);
        out["revision"] = revision;
        JsonArray chains = out["chains"].to<JsonArray>();
        for (const auto &c : lib.chains)
        {
            JsonObject obj = chains.add<JsonObject>();
            obj["id"] = c.id.string();
            if (!c.code.isEmpty())
                obj["code"] = c.code.c_str();
            obj["name"] = c.name.c_str();
            obj["first_bp"] = c.first_bp;
            obj["increment_bp"] = c.increment_bp;
            obj["enabled"] = c.enabled;
            JsonArray steps = obj["steps"].to<JsonArray>();
            for (const auto &s : c.steps)
                SysPrescript::Encode(s, steps.add<JsonObject>());
        }
        return !out.overflowed();
    }

    bool SaveLibrary(SystemLang_t lang)
    {
        if (!s_ready || !HAL::FatStorage::IsMountedForEsp() || s_library.revision == UINT32_MAX)
            return false;
        JsonDocument doc(SysPsramJsonAllocator::Instance());
        if (!EncodeV3(s_library, lang, s_library.revision + 1, doc))
            return false;
        if (!SysPrescript::WriteJson(HAL::FatStorage::FileSystem(), TerminalLang::SpecialsPath(lang), doc))
            return false;
        ++s_library.revision;
        return true;
    }

    // 兼容上一代 schema 1（集中库引用）→ 先升级为 schema 2，再统一升到 schema 3。
    bool UpgradeV1ToV2(JsonDocument &doc, SystemLang_t lang)
    {
        if (!doc["schema_version"].is<unsigned>() || doc["schema_version"].as<unsigned>() != 1 ||
            !doc["revision"].is<uint32_t>() || strcmp(doc["lang"] | "", TerminalLang::Code(lang)) != 0 ||
            !doc["pure_specials"].is<JsonArray>() || !doc["character_chains"].is<JsonArray>())
            return false;
        JsonDocument refs(SysPsramJsonAllocator::Instance());
        JsonArray ids = refs.to<JsonArray>();
        for (JsonObjectConst pure : doc["pure_specials"].as<JsonArrayConst>())
            ids.add(pure["content_id"]);
        for (JsonObjectConst chain : doc["character_chains"].as<JsonArrayConst>())
            for (JsonObjectConst step : chain["steps"].as<JsonArrayConst>())
                ids.add(step["content_id"]);
        return !refs.overflowed() && SysPrescript::MigrateLibrary(lang, "special", ids, doc);
    }

    // 将 schema 2（contents[] + pure_specials[] + character_chains[]）无损转换为 schema 3（chains[] 内嵌 steps）。
    bool MigrateV2ToV3(const JsonDocument &v2, SystemLang_t lang, JsonDocument &v3)
    {
        PrescriptLibrary content_pool;
        if (!SysPrescript::DecodeLibrary(v2, lang, "special", content_pool) ||
            !v2["pure_specials"].is<JsonArrayConst>() ||
            !v2["character_chains"].is<JsonArrayConst>())
            return false;

        v3.clear();
        v3["schema_version"] = 3;
        v3["library_id"] = content_pool.id.string();
        v3["kind"] = "special";
        v3["lang"] = TerminalLang::Code(lang);
        v3["revision"] = content_pool.revision;
        JsonArray chains = v3["chains"].to<JsonArray>();

        // 1) 原纯特殊指令 → 1 步链条（increment_bp = 0）。
        for (JsonObjectConst pure : v2["pure_specials"].as<JsonArrayConst>())
        {
            PrescriptId chain_id, content_id;
            if (!chain_id.parse(pure["id"] | "") || !content_id.parse(pure["content_id"] | "") ||
                !pure["probability_bp"].is<uint16_t>() || pure["probability_bp"].as<unsigned>() > 10000)
                return false;
            const PrescriptContent *content = SysPrescript::Find(content_pool, content_id);
            if (!content)
                return false;
            const char *legacy = pure["legacy_id"].is<const char *>() ? pure["legacy_id"].as<const char *>() : "";
            JsonObject c = chains.add<JsonObject>();
            c["id"] = chain_id.string();
            if (legacy[0] != '\0')
                c["code"] = legacy;
            c["name"] = legacy[0] != '\0' ? legacy : (lang == LANG_ZH ? "特殊指令" : "Special");
            c["first_bp"] = pure["probability_bp"].as<uint16_t>();
            c["increment_bp"] = 0;
            c["enabled"] = true;
            JsonArray steps = c["steps"].to<JsonArray>();
            SysPrescript::Encode(*content, steps.add<JsonObject>());
        }

        // 2) 原人物链条 → 多步链条（内嵌每步完整正文属性，保留步骤原 UUID）。
        for (JsonObjectConst ch : v2["character_chains"].as<JsonArrayConst>())
        {
            PrescriptId chain_id;
            if (!chain_id.parse(ch["id"] | "") || !ch["name"].is<const char *>() ||
                !ch["base_bp"].is<uint16_t>() || !ch["increment_bp"].is<uint16_t>() ||
                !ch["steps"].is<JsonArrayConst>())
                return false;
            const char *legacy = ch["legacy_id"].is<const char *>() ? ch["legacy_id"].as<const char *>() : "";
            JsonObject c = chains.add<JsonObject>();
            c["id"] = chain_id.string();
            if (legacy[0] != '\0')
                c["code"] = legacy;
            c["name"] = ch["name"].as<const char *>();
            c["first_bp"] = ch["base_bp"].as<uint16_t>();
            c["increment_bp"] = ch["increment_bp"].as<uint16_t>();
            c["enabled"] = true;
            JsonArray steps = c["steps"].to<JsonArray>();
            for (JsonObjectConst st : ch["steps"].as<JsonArrayConst>())
            {
                PrescriptId step_id, content_id;
                if (!step_id.parse(st["id"] | "") || !content_id.parse(st["content_id"] | ""))
                    return false;
                const PrescriptContent *content = SysPrescript::Find(content_pool, content_id);
                if (!content)
                    return false;
                JsonObject encoded = steps.add<JsonObject>();
                SysPrescript::Encode(*content, encoded);
                encoded["id"] = step_id.string(); // 保持链内步骤 UUID 唯一，即便旧数据里两步复用过正文。
            }
        }
        return !v3.overflowed();
    }

    bool CopyContentValidated(const PrescriptContent &src, PrescriptContent &dst)
    {
        JsonDocument temp(SysPsramJsonAllocator::Instance());
        SysPrescript::Encode(src, temp.to<JsonObject>());
        if (temp.overflowed())
            return false;
        return SysPrescript::Decode(temp.as<JsonObjectConst>(), dst);
    }
}

void SysSpecials::begin(SystemLang_t lang)
{
    current_lang_ = lang;
    s_loaded = true;
    s_ready = false;
    s_library = SpecialLibrary{};
    s_state = SpecialActiveState{};
    ++s_state_revision;

    JsonDocument doc(SysPsramJsonAllocator::Instance());
    if (!HAL::FatStorage::IsMountedForEsp() ||
        !SysPrescript::ReadJson(HAL::FatStorage::FileSystem(), TerminalLang::SpecialsPath(lang), doc))
    {
        Serial.println("[特殊指令] 指令库不可用，保留原文件；本次仅允许抽取普通指令。");
        return;
    }

    const unsigned schema = doc["schema_version"].is<unsigned>() ? doc["schema_version"].as<unsigned>() : 0;
    bool migrated = false;
    if (schema == 1)
    {
        if (!UpgradeV1ToV2(doc, lang))
        {
            Serial.println("[特殊指令] schema 1 迁移失败，已停用特殊抽取并保留原数据。");
            return;
        }
        JsonDocument v3(SysPsramJsonAllocator::Instance());
        if (!MigrateV2ToV3(doc, lang, v3))
        {
            Serial.println("[特殊指令] schema 2→3 转换失败，已停用特殊抽取并保留原数据。");
            return;
        }
        doc = std::move(v3);
        migrated = true;
    }
    else if (schema == 2)
    {
        JsonDocument v3(SysPsramJsonAllocator::Instance());
        if (!MigrateV2ToV3(doc, lang, v3))
        {
            Serial.println("[特殊指令] schema 2→3 迁移失败，已停用特殊抽取并保留原数据。");
            return;
        }
        doc = std::move(v3);
        migrated = true;
    }

    SpecialLibrary parsed;
    if (!ParseV3(doc, lang, parsed))
    {
        Serial.println("[特殊指令] schema 3 校验失败，已停用特殊抽取并保留原数据。");
        return;
    }
    if (migrated && !SysPrescript::WriteJson(HAL::FatStorage::FileSystem(), TerminalLang::SpecialsPath(lang), doc))
    {
        Serial.println("[特殊指令] schema 3 迁移落盘失败，已停用特殊抽取并保留原数据。");
        return;
    }

    s_library = std::move(parsed);
    s_ready = true;
    LoadNvsState(lang);
    if (migrated)
        Serial.printf("[特殊指令] %s特殊库已无损升级至 schema 3（共 %u 条链条）。\n",
                      TerminalLang::Code(lang), static_cast<unsigned>(s_library.chains.size()));
}

bool SysSpecials::isLoaded(SystemLang_t lang) const { return s_loaded && lang == current_lang_; }
bool SysSpecials::ready(SystemLang_t lang) const { return isLoaded(lang) && s_ready && HAL::FatStorage::IsMountedForEsp(); }
PrescriptId SysSpecials::libraryId() const { return s_ready ? s_library.id : PrescriptId{}; }
uint32_t SysSpecials::revision() const { return s_ready ? s_library.revision : 0; }
size_t SysSpecials::chainCount() const { return (s_ready && HAL::FatStorage::IsMountedForEsp()) ? s_library.chains.size() : 0; }

const SpecialChain *SysSpecials::chainAt(size_t index) const
{
    return index < chainCount() ? &s_library.chains[index] : nullptr;
}

const SpecialChain *SysSpecials::findChain(const PrescriptId &id) const
{
    if (!s_ready || !HAL::FatStorage::IsMountedForEsp() || id.empty())
        return nullptr;
    for (const auto &c : s_library.chains)
        if (c.id == id)
            return &c;
    return nullptr;
}

const SpecialChain *SysSpecials::findChainByQuery(const String &query) const
{
    if (!s_ready || !HAL::FatStorage::IsMountedForEsp() || query.isEmpty())
        return nullptr;
    for (const auto &c : s_library.chains)
        if (MatchesChain(c, query))
            return &c;
    return nullptr;
}

const SpecialActiveState &SysSpecials::activeState() const { return s_state; }
bool SysSpecials::isActiveChain(const PrescriptId &chain_id) const
{
    return s_state.isActive() && s_state.active_chain == chain_id;
}

int SysSpecials::activeNextStepIndex(const SpecialChain &chain) const
{
    if (!isActiveChain(chain.id))
        return -1;
    return FindStepIndex(chain, s_state.next_step);
}

bool SysSpecials::selectRandom(PrescriptContent &out, PrescriptSelection &selection) const
{
    PrescriptSelection selected;
    selected.lang = current_lang_;
    selected.action = SpecialCommitAction::None;
    selected.expected_active_chain = s_state.active_chain;
    selected.expected_next_step = s_state.next_step;
    selected.expected_miss_count = s_state.miss_count;
    selected.state_revision = s_state_revision;
    selected.rules_revision = s_library.revision;

    if (s_ready && HAL::FatStorage::IsMountedForEsp())
    {
        // 1) 活跃态：严格互斥，仅结算当前活跃链条（抽歪递增保底：first_bp + miss_count * increment_bp）。
        if (s_state.isActive())
        {
            const SpecialChain *active = findChain(s_state.active_chain);
            const int pos = active ? FindStepIndex(*active, s_state.next_step) : -1;
            if (active && active->enabled && pos >= 0)
            {
                const uint32_t escalated = static_cast<uint32_t>(active->first_bp) +
                                           static_cast<uint32_t>(s_state.miss_count) * static_cast<uint32_t>(active->increment_bp);
                const uint32_t prob_bp = escalated > 10000U ? 10000U : escalated;
                if (static_cast<uint32_t>(random(10000)) < prob_bp)
                {
                    if (!SysPrescript::Prepare(active->steps[static_cast<size_t>(pos)], current_lang_, out).ok())
                        return false;
                    const size_t next_pos = static_cast<size_t>(pos) + 1;
                    if (next_pos >= active->steps.size())
                    {
                        selected.action = SpecialCommitAction::Reset;
                    }
                    else
                    {
                        selected.action = SpecialCommitAction::Advance;
                        selected.next_active_chain = active->id;
                        selected.next_step = active->steps[next_pos].id;
                        selected.next_miss_count = 0;
                    }
                    selection = selected;
                    return true;
                }
                // 抽歪：退回普通指令，并累加 miss_count 提升下次命中概率。
                if (!SysOrdinaryPrescripts::Draw(current_lang_, out))
                    return false;
                selected.action = SpecialCommitAction::Miss;
                selected.next_active_chain = active->id;
                selected.next_step = s_state.next_step;
                selected.next_miss_count = s_state.miss_count < 10000 ? static_cast<uint16_t>(s_state.miss_count + 1) : 10000;
                selection = selected;
                return true;
            }
        }
        else
        {
            // 2) 空闲态：每条启用且非空的链条各自独立结算 first_bp，多命中均匀随机选一条。
            size_t winners[PrescriptConst::MAX_CHAR_CHAINS];
            size_t winner_count = 0;
            for (size_t i = 0; i < s_library.chains.size(); ++i)
            {
                const auto &c = s_library.chains[i];
                if (!c.enabled || c.steps.empty() || c.first_bp == 0)
                    continue;
                if (static_cast<uint32_t>(random(10000)) < c.first_bp)
                    winners[winner_count++] = i;
            }
            if (winner_count > 0)
            {
                const size_t picked_idx = winner_count == 1 ? winners[0] : winners[static_cast<size_t>(random(winner_count))];
                const auto &chain = s_library.chains[picked_idx];
                if (!SysPrescript::Prepare(chain.steps[0], current_lang_, out).ok())
                    return false;
                if (chain.steps.size() > 1)
                {
                    selected.action = SpecialCommitAction::Advance;
                    selected.next_active_chain = chain.id;
                    selected.next_step = chain.steps[1].id;
                    selected.next_miss_count = 0;
                }
                else
                {
                    // 1 步链条触发即完成，保持空闲可重复触发。
                    selected.action = SpecialCommitAction::None;
                }
                selection = selected;
                return true;
            }
        }
    }

    if (!SysOrdinaryPrescripts::Draw(current_lang_, out))
        return false;
    selection = selected;
    return true;
}

bool SysSpecials::selectForced(const String &id, PrescriptContent &out, PrescriptSelection &selection) const
{
    const auto status = selectTarget(id, nullptr, -1, false, out, selection);
    if (status == SysSpecialSelectStatus::Ok)
        return true;
    if (status == SysSpecialSelectStatus::OutOfMemory)
        return false;

    PrescriptSelection fallback;
    fallback.lang = current_lang_;
    fallback.action = SpecialCommitAction::None;
    fallback.state_revision = s_state_revision;
    fallback.rules_revision = s_library.revision;
    const String message = current_lang_ == LANG_ZH
                               ? String("未找到对应条目：ID [") + id + "]"
                               : String("No matching entry: ID [") + id + "]";
    PrescriptContentView content(message.c_str());
    content.color = 0xF800;
    content.title = current_lang_ == LANG_ZH ? "【 指令检索失败 】" : "[ PRESCRIPT NOT FOUND ]";
    content.flags = PRESCRIPT_ALERT;
    if (!SysPrescript::Prepare(content, current_lang_, out).ok())
        return false;
    selection = fallback;
    return true;
}

SysSpecialSelectStatus SysSpecials::selectTarget(const String &chain_query, const PrescriptId *step_id,
                                                 int32_t step_index, bool use_continue,
                                                 PrescriptContent &out, PrescriptSelection &selection) const
{
    if (!s_ready || !HAL::FatStorage::IsMountedForEsp())
        return SysSpecialSelectStatus::NotFound;

    const SpecialChain *chain = findChainByQuery(chain_query);
    if (!chain)
        return SysSpecialSelectStatus::NotFound;
    if (chain->steps.empty())
        return SysSpecialSelectStatus::EmptyChain;

    size_t pos = 0;
    if (step_id && !step_id->empty())
    {
        const int found = FindStepIndex(*chain, *step_id);
        if (found < 0)
            return SysSpecialSelectStatus::StepNotFound;
        pos = static_cast<size_t>(found);
    }
    else if (step_index >= 0)
    {
        if (static_cast<size_t>(step_index) >= chain->steps.size())
            return SysSpecialSelectStatus::StepNotFound;
        pos = static_cast<size_t>(step_index);
    }
    else if (use_continue && isActiveChain(chain->id))
    {
        const int found = FindStepIndex(*chain, s_state.next_step);
        pos = found >= 0 ? static_cast<size_t>(found) : 0;
    }

    if (!SysPrescript::Prepare(chain->steps[pos], current_lang_, out).ok())
        return SysSpecialSelectStatus::OutOfMemory;

    PrescriptSelection selected;
    selected.lang = current_lang_;
    selected.expected_active_chain = s_state.active_chain;
    selected.expected_next_step = s_state.next_step;
    selected.expected_miss_count = s_state.miss_count;
    selected.state_revision = s_state_revision;
    selected.rules_revision = s_library.revision;

    if (pos + 1 < chain->steps.size())
    {
        selected.action = SpecialCommitAction::Advance;
        selected.next_active_chain = chain->id;
        selected.next_step = chain->steps[pos + 1].id;
        selected.next_miss_count = 0;
    }
    else
    {
        // 触发最后一步后结束本轮，若原处于活跃态则清回空闲；若原已空闲则无需写 NVS。
        selected.action = s_state.isActive() ? SpecialCommitAction::Reset : SpecialCommitAction::None;
    }
    selection = selected;
    return SysSpecialSelectStatus::Ok;
}

bool SysSpecials::commit(const PrescriptSelection &selection)
{
    if (selection.action == SpecialCommitAction::None)
        return true;
    if (!s_ready || selection.lang != current_lang_ ||
        selection.state_revision != s_state_revision ||
        selection.rules_revision != s_library.revision ||
        s_state.active_chain != selection.expected_active_chain ||
        s_state.next_step != selection.expected_next_step ||
        s_state.miss_count != selection.expected_miss_count)
        return false;

    SpecialActiveState next;
    if (selection.action == SpecialCommitAction::Advance || selection.action == SpecialCommitAction::Miss)
    {
        next.active_chain = selection.next_active_chain;
        next.next_step = selection.next_step;
        next.miss_count = selection.next_miss_count;
    }
    // Reset 保持 next 为全空空闲态。
    if (!SaveNvsState(current_lang_, next))
        return false;
    s_state = next;
    ++s_state_revision;
    return true;
}

bool SysSpecials::hasID(const String &id) const
{
    return findChainByQuery(id) != nullptr;
}

bool SysSpecials::textByID(const String &id, String &out) const
{
    const SpecialChain *chain = findChainByQuery(id);
    if (!chain || chain->steps.empty())
        return false;
    size_t pos = 0;
    if (isActiveChain(chain->id))
    {
        const int idx = FindStepIndex(*chain, s_state.next_step);
        if (idx >= 0)
            pos = static_cast<size_t>(idx);
    }
    out = chain->steps[pos].text.c_str();
    return true;
}

SysOpResult SysSpecials::exportLibrary(SystemLang_t lang, JsonDocument &out) const
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!ready(lang))
        return SysOpResult::Error("STORAGE_UNAVAILABLE");
    if (!EncodeV3(s_library, lang, s_library.revision, out))
        return SysOpResult::Error("OUT_OF_MEMORY");
    return SysOpResult::Ok("OK");
}

SysOpResult SysSpecials::replaceLibrary(const JsonDocument &doc, uint32_t expected)
{
    return replaceLibrary(current_lang_, doc, expected);
}

SysOpResult SysSpecials::replaceLibrary(SystemLang_t lang, const JsonDocument &doc, uint32_t expected)
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!s_ready || !HAL::FatStorage::IsMountedForEsp())
        return SysOpResult::Error("STORAGE_UNAVAILABLE");
    if (s_state.isActive())
        return SysOpResult::Error("STATE_CONFLICT");
    if (expected != s_library.revision || expected == UINT32_MAX ||
        !doc["revision"].is<uint32_t>() || doc["revision"].as<uint32_t>() != expected + 1)
        return SysOpResult::Error("REVISION_CONFLICT");

    SpecialLibrary next;
    if (!ParseV3(doc, lang, next))
        return SysOpResult::Error("INVALID_LIBRARY");
    if (next.id != s_library.id)
        return SysOpResult::Error("LIBRARY_CONFLICT");
    if (!SysPrescript::WriteJson(HAL::FatStorage::FileSystem(), TerminalLang::SpecialsPath(lang), doc))
        return SysOpResult::Error("SAVE_FAILED");
    s_library = std::move(next);
    return SysOpResult::Ok("UPDATED");
}

SysOpResult SysSpecials::saveChain(SystemLang_t lang, const SpecialChainMeta &meta, bool has_name, bool has_code,
                                   bool clear_code, bool has_first_bp, bool has_increment_bp, bool has_enabled,
                                   PrescriptId *out_id)
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!ready(lang))
        return SysOpResult::Error("STORAGE_UNAVAILABLE");

    if (meta.id.empty())
    {
        // 新建链条：必须有标题和两个概率，允许 0 步骤空链条。
        if (!has_name || !ValidateSingleLineText(meta.name.c_str(), 1, kChainNameMaxBytes))
            return SysOpResult::Error("INVALID_TITLE");
        if (!has_first_bp || !has_increment_bp || meta.first_bp > 10000 || meta.increment_bp > 10000)
            return SysOpResult::Error("ARG_RANGE");
        if (s_library.chains.size() >= PrescriptConst::MAX_CHAR_CHAINS)
            return SysOpResult::Error("FULL");
        if (has_code && !clear_code && meta.code.length() > 0)
        {
            if (!ValidateSingleLineText(meta.code.c_str(), 1, kChainCodeMaxBytes))
                return SysOpResult::Error("ARG_FORMAT", "code");
            if (CodeTakenByOther(meta.code.c_str(), nullptr))
                return SysOpResult::Error("ALREADY_EXISTS", "code");
        }

        SpecialChain chain;
        do
        {
            chain.id = PrescriptId::generate();
        } while (findChain(chain.id) != nullptr);
        if (!chain.name.assign(meta.name.c_str()))
            return SysOpResult::Error("OUT_OF_MEMORY");
        if (has_code && !clear_code && meta.code.length() > 0 && !chain.code.assign(meta.code.c_str()))
            return SysOpResult::Error("OUT_OF_MEMORY");
        chain.first_bp = meta.first_bp;
        chain.increment_bp = meta.increment_bp;
        chain.enabled = has_enabled ? meta.enabled : true;

        const PrescriptId created_id = chain.id;
        s_library.chains.push_back(std::move(chain));
        if (!SaveLibrary(lang))
        {
            s_library.chains.pop_back();
            return SysOpResult::Error("SAVE_FAILED");
        }
        if (out_id)
            *out_id = created_id;
        return SysOpResult::Ok("SAVED", created_id.string());
    }

    // 修改已有链条：与当前活跃链条严格互斥。
    SpecialChain *existing = FindChainMut(meta.id);
    if (!existing)
        return SysOpResult::Error("NOT_FOUND");
    if (isActiveChain(existing->id))
        return SysOpResult::Error("STATE_CONFLICT");

    if (has_name && !ValidateSingleLineText(meta.name.c_str(), 1, kChainNameMaxBytes))
        return SysOpResult::Error("INVALID_TITLE");
    if ((has_first_bp && meta.first_bp > 10000) || (has_increment_bp && meta.increment_bp > 10000))
        return SysOpResult::Error("ARG_RANGE");
    if (has_code && !clear_code && meta.code.length() > 0)
    {
        if (!ValidateSingleLineText(meta.code.c_str(), 1, kChainCodeMaxBytes))
            return SysOpResult::Error("ARG_FORMAT", "code");
        if (CodeTakenByOther(meta.code.c_str(), &existing->id))
            return SysOpResult::Error("ALREADY_EXISTS", "code");
    }

    const SysPsramString prev_name = existing->name;
    const SysPsramString prev_code = existing->code;
    const uint16_t prev_first = existing->first_bp;
    const uint16_t prev_inc = existing->increment_bp;
    const bool prev_enabled = existing->enabled;

    if (has_name && !existing->name.assign(meta.name.c_str()))
        return SysOpResult::Error("OUT_OF_MEMORY");
    if (clear_code)
    {
        existing->code.clear();
    }
    else if (has_code)
    {
        if (meta.code.length() == 0)
            existing->code.clear();
        else if (!existing->code.assign(meta.code.c_str()))
        {
            existing->name = prev_name;
            return SysOpResult::Error("OUT_OF_MEMORY");
        }
    }
    if (has_first_bp)
        existing->first_bp = meta.first_bp;
    if (has_increment_bp)
        existing->increment_bp = meta.increment_bp;
    if (has_enabled)
        existing->enabled = meta.enabled;

    if (!SaveLibrary(lang))
    {
        existing->name = prev_name;
        existing->code = prev_code;
        existing->first_bp = prev_first;
        existing->increment_bp = prev_inc;
        existing->enabled = prev_enabled;
        return SysOpResult::Error("SAVE_FAILED");
    }
    if (out_id)
        *out_id = existing->id;
    return SysOpResult::Ok("SAVED", existing->id.string());
}

SysOpResult SysSpecials::deleteChain(SystemLang_t lang, const PrescriptId &chain_id)
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!ready(lang))
        return SysOpResult::Error("STORAGE_UNAVAILABLE");
    if (isActiveChain(chain_id))
        return SysOpResult::Error("STATE_CONFLICT");

    for (size_t i = 0; i < s_library.chains.size(); ++i)
    {
        if (s_library.chains[i].id == chain_id)
        {
            SpecialChain removed = std::move(s_library.chains[i]);
            s_library.chains.erase(s_library.chains.begin() + i);
            if (SaveLibrary(lang))
                return SysOpResult::Ok("DELETED", chain_id.string());
            s_library.chains.insert(s_library.chains.begin() + i, std::move(removed));
            return SysOpResult::Error("SAVE_FAILED");
        }
    }
    return SysOpResult::Error("NOT_FOUND");
}

SysOpResult SysSpecials::addStep(SystemLang_t lang, const PrescriptId &chain_id, const PrescriptContent &item,
                                 bool has_index, size_t insert_index, PrescriptContent *out_saved, size_t *out_index)
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!ready(lang))
        return SysOpResult::Error("STORAGE_UNAVAILABLE");

    SpecialChain *chain = FindChainMut(chain_id);
    if (!chain)
        return SysOpResult::Error("NOT_FOUND");
    if (isActiveChain(chain->id))
        return SysOpResult::Error("STATE_CONFLICT");
    if (chain->steps.size() >= PrescriptConst::MAX_CHAIN_STEPS)
        return SysOpResult::Error("FULL");

    PrescriptContent temp;
    temp.id = item.id.empty() ? PrescriptId::generate() : item.id;
    if (item.id.empty())
    {
        while (FindStepIndex(*chain, temp.id) >= 0)
            temp.id = PrescriptId::generate();
    }
    else if (FindStepIndex(*chain, temp.id) >= 0)
    {
        return SysOpResult::Error("ALREADY_EXISTS");
    }
    if (!temp.text.assign(item.text.c_str()) ||
        ((item.flags & PRESCRIPT_HAS_TITLE) && !temp.title.assign(item.title.c_str())))
        return SysOpResult::Error("OUT_OF_MEMORY");
    temp.color = item.color;
    temp.audio = item.audio;
    temp.flags = item.flags;

    PrescriptContent staged;
    if (!CopyContentValidated(temp, staged))
        return SysOpResult::Error("INVALID_CONTENT");

    const PrescriptId saved_id = staged.id;
    const size_t pos = has_index && insert_index <= chain->steps.size() ? insert_index : chain->steps.size();
    chain->steps.insert(chain->steps.begin() + pos, std::move(staged));
    if (!SaveLibrary(lang))
    {
        chain->steps.erase(chain->steps.begin() + pos);
        return SysOpResult::Error("SAVE_FAILED");
    }
    if (out_saved)
        (void)CopyContentValidated(chain->steps[pos], *out_saved);
    if (out_index)
        *out_index = pos;
    return SysOpResult::Ok("ADDED", saved_id.string());
}

SysOpResult SysSpecials::updateStep(SystemLang_t lang, const PrescriptId &chain_id, const PrescriptId &step_id,
                                    const PrescriptContent &updated)
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!ready(lang))
        return SysOpResult::Error("STORAGE_UNAVAILABLE");

    SpecialChain *chain = FindChainMut(chain_id);
    if (!chain)
        return SysOpResult::Error("NOT_FOUND");
    if (isActiveChain(chain->id))
        return SysOpResult::Error("STATE_CONFLICT");

    const int idx = FindStepIndex(*chain, step_id);
    if (idx < 0)
        return SysOpResult::Error("NOT_FOUND");

    PrescriptContent staged;
    if (!CopyContentValidated(updated, staged) || staged.id != step_id)
        return SysOpResult::Error("INVALID_CONTENT");

    PrescriptContent prev = std::move(chain->steps[static_cast<size_t>(idx)]);
    chain->steps[static_cast<size_t>(idx)] = std::move(staged);
    if (!SaveLibrary(lang))
    {
        chain->steps[static_cast<size_t>(idx)] = std::move(prev);
        return SysOpResult::Error("SAVE_FAILED");
    }
    return SysOpResult::Ok("UPDATED", step_id.string());
}

SysOpResult SysSpecials::deleteStep(SystemLang_t lang, const PrescriptId &chain_id, const PrescriptId &step_id)
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!ready(lang))
        return SysOpResult::Error("STORAGE_UNAVAILABLE");

    SpecialChain *chain = FindChainMut(chain_id);
    if (!chain)
        return SysOpResult::Error("NOT_FOUND");
    if (isActiveChain(chain->id))
        return SysOpResult::Error("STATE_CONFLICT");

    const int idx = FindStepIndex(*chain, step_id);
    if (idx < 0)
        return SysOpResult::Error("NOT_FOUND");

    PrescriptContent removed = std::move(chain->steps[static_cast<size_t>(idx)]);
    chain->steps.erase(chain->steps.begin() + idx);
    if (!SaveLibrary(lang))
    {
        chain->steps.insert(chain->steps.begin() + idx, std::move(removed));
        return SysOpResult::Error("SAVE_FAILED");
    }
    return SysOpResult::Ok("DELETED", step_id.string());
}

SysOpResult SysSpecials::reorderSteps(SystemLang_t lang, const PrescriptId &chain_id,
                                      const SysPsramVector<PrescriptId> &ordered_step_ids)
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!ready(lang))
        return SysOpResult::Error("STORAGE_UNAVAILABLE");

    SpecialChain *chain = FindChainMut(chain_id);
    if (!chain)
        return SysOpResult::Error("NOT_FOUND");
    if (isActiveChain(chain->id))
        return SysOpResult::Error("STATE_CONFLICT");

    const size_t n = chain->steps.size();
    if (ordered_step_ids.size() != n)
        return SysOpResult::Error("INVALID_CONTENT", "step_ids");

    SysPsramVector<size_t> mapping;
    mapping.reserve(n);
    for (size_t i = 0; i < n; ++i)
    {
        const int old_idx = FindStepIndex(*chain, ordered_step_ids[i]);
        if (old_idx < 0)
            return SysOpResult::Error("INVALID_CONTENT", "step_ids");
        for (size_t j = 0; j < mapping.size(); ++j)
            if (mapping[j] == static_cast<size_t>(old_idx))
                return SysOpResult::Error("INVALID_CONTENT", "step_ids");
        mapping.push_back(static_cast<size_t>(old_idx));
    }

    SysPsramVector<PrescriptContent> reordered;
    reordered.reserve(n);
    for (size_t i = 0; i < n; ++i)
    {
        PrescriptContent copy;
        if (!CopyContentValidated(chain->steps[mapping[i]], copy))
            return SysOpResult::Error("OUT_OF_MEMORY");
        reordered.push_back(std::move(copy));
    }

    SysPsramVector<PrescriptContent> prev = std::move(chain->steps);
    chain->steps = std::move(reordered);
    if (!SaveLibrary(lang))
    {
        chain->steps = std::move(prev);
        return SysOpResult::Error("SAVE_FAILED");
    }
    return SysOpResult::Ok("REORDERED", chain_id.string());
}

SysOpResult SysSpecials::resetState(SystemLang_t lang)
{
    if (!isLoaded(lang))
        return SysOpResult::Error("LANG_NOT_LOADED");
    if (!ready(lang))
        return SysOpResult::Error("STORAGE_UNAVAILABLE");
    const SpecialActiveState idle;
    if (!SaveNvsState(lang, idle))
        return SysOpResult::Error("SAVE_FAILED");
    s_state = idle;
    ++s_state_revision;
    return SysOpResult::Ok("RESET");
}
