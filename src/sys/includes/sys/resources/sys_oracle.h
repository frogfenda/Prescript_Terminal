/* 【模块职责】纺织机独立内容库、分类和相对权重；去重状态只归本模块。 */
#pragma once
#include "sys/resources/sys_prescript.h"
struct OracleAnswer {
    PrescriptContent content;
};
class SysOracle {
    SystemLang_t loaded_lang_ = LANG_ZH;
    bool ensureLoaded(SystemLang_t lang);
public:
    void begin(SystemLang_t lang);
    SystemLang_t loadedLang() const { return loaded_lang_; }
    bool isLoaded(SystemLang_t lang) const;
    bool ready(SystemLang_t lang) const;
    PrescriptId libraryId() const;
    uint32_t revision() const;
    size_t count() const;
    const PrescriptContent *at(size_t index) const;
    const PrescriptContent *find(const PrescriptId &id) const;
    bool isContentInUse(const PrescriptId &id) const;
    /** 返回独立快照，当前内容库编辑/语言切换不影响已抽到的答案。缺失资源使用内置提示。 */
    bool drawByType(const char *type,SystemLang_t lang,OracleAnswer &out);
    /** 导出完整 schema 2 纺织机库（含分类与权重条目）。 */
    SysOpResult exportLibrary(SystemLang_t lang, JsonDocument &out) const;
    /** 单条内容增删改（仅限当前已加载语言；被分类权重引用时拒绝删除并返回 CONTENT_IN_USE）。 */
    SysOpResult addContent(SystemLang_t lang, const PrescriptContent &item, bool check_revision = false,
                           uint32_t expected_revision = 0, PrescriptContent *out_saved = nullptr);
    SysOpResult updateContent(SystemLang_t lang, const PrescriptContent &content, bool check_revision = false,
                              uint32_t expected_revision = 0);
    SysOpResult deleteContent(SystemLang_t lang, const PrescriptId &id, bool check_revision = false,
                              uint32_t expected_revision = 0);
    /** 整库编辑：同库UUID、版本、权重和本库内容引用校验通过后同文件提交。 */
    SysOpResult replaceLibrary(const JsonDocument &document,uint32_t expected_revision);
    SysOpResult replaceLibrary(SystemLang_t lang, const JsonDocument &document, uint32_t expected_revision);

};
extern SysOracle sysOracle;
