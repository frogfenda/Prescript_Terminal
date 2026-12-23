/*
【模块职责】指令解码渲染实现。

AppPrescript 只负责“抽取哪条指令、什么时候进入 CHAOS/DECODE/DONE 状态”；
本文件负责“这条指令在 428×142 大屏上怎么排版、怎么乱码、怎么逐步解码、完成态怎么滚动”。

本轮大屏适配重点：
1. 不再使用旧 284×76 时代的固定行数、固定列数和 x=280 滚动条；
2. 每次绘制前根据 HAL_Get_Screen_Width/Height 和当前字体行高动态计算排版；
3. 四种解码动画全部保留：矩阵锁定、光标逐字、单字故障、全局波动；
4. 中英文都统一走 HAL 的 U8g2 字体管线，避免英文仍使用旧 6×8 小字；
5. 所有新增串口保持中文，本文件当前不新增常态串口输出，避免动画阶段刷屏。
*/
#include "ui/ui_prescript_decoder.h"
#include "ui/ui_text.h"
#include "ui/ui_theme.h"
#include "hal/hal.h"
#include <esp_heap_caps.h>

namespace UIPrescript {

namespace {

// 四种阻塞式解码动画的原有节奏参数。这里保留节奏，只把坐标和行列改为响应式。
static const int ANIM1_FRAMES = 22;
static const int ANIM1_DELAY = 26;
static const int ANIM2_SPEED_DELAY = 30;
static const int ANIM3_GLITCH_COUNT = 4;
static const int ANIM3_GLITCH_DELAY = 20;
static const int ANIM4_BASE_FRAMES = 6;
static const int ANIM4_DELAY = 20;

static const int CACHE_SIZE = 300;
// 乱码字符池惰性分配在 PSRAM，释放 1.2 KiB 常驻内部 DRAM。
static char (*g_glitchPool)[4] = nullptr;

bool ensureGlitchPool()
{
    if (g_glitchPool)
        return true;
    g_glitchPool = reinterpret_cast<char (*)[4]>(
        heap_caps_calloc_prefer(CACHE_SIZE, 4, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT));
    return g_glitchPool != nullptr;
}

// 乱码池只提供尚未辨认的文书字符；不以网络入侵或致命故障措辞充当普通接收动画。
const char* GLOBAL_CHINESE_DICT = "指令接收等待文字残片序列排列校对记录纸张墨迹信封编号日期时刻姓名收件归档封存缺页空白模糊辨认抄录传递回执终端";

// 动态布局仍然需要固定上限，避免栈数组随屏幕尺寸无限增长。
static const int MAX_RENDER_LINES = TextLayout::MaxLines;
static const int MAX_GRID_COLS = 96;
static const int CHAOS_ROW_BUFFER_BYTES = 512;

struct DecoderMetrics
{
    int screenW;
    int screenH;
    int marginX;
    int topY;
    int rowH;
    int maxLines;
    int textW;        // 正文换行安全宽度：专门防止行尾中文字形被裁切
    int chaosTextW;   // CHAOS 乱码填充宽度：保持视觉铺满，不跟随正文安全余量缩小
    int rightGuard;
    int cellW;
    int maxCols;
    int scrollbarX;
    int scrollbarW;
};

int utf8Len(const char* s)
{
    return UIText::Utf8CharLen((unsigned char)*s);
}

void procedure(ProcedureTick cb)
{
    if (cb) cb();
}

/**
 * 计算指令页当前布局。
 *
 * 这一步是大屏适配的核心：
 * - 不直接写死 4 行 / 45 列；
 * - 使用当前字体行高决定能显示多少行；
 * - 使用当前字体的 cellWidth 估算乱码矩阵列数；
 * - 滚动条永远贴近当前逻辑画布右边缘，而不是固定 x=280。
 */
DecoderMetrics metrics(SystemLang_t lang)
{
    DecoderMetrics m;
    m.screenW = HAL_Get_Screen_Width();
    m.screenH = HAL_Get_Screen_Height();

    /*
     * 指令抽取页使用 428×142 全屏画布。
     * 旧布局的上下边距和行距偏保守，换到大屏后只能显示少量行，
     * 乱码矩阵和最终指令都会集中在屏幕上半部。这里改成指令页专用的紧凑排版：
     * - 左右边距只保留必要安全距离；
     * - 顶部从更靠上位置开始；
     * - 行距按字体 baseline 推导，充分利用高度；
     * - 底部只保留字形下沿和滚动条所需空间。
     */
    m.marginX = max(8, m.screenW / 54);
    m.topY = max(6, m.screenH / 24);

    int fontBaseline = HAL_Get_Font_Baseline(HAL_FONT_BODY);
    int fontLineH = HAL_Get_Font_Line_Height(HAL_FONT_BODY);
    m.rowH = max(fontBaseline + 2, fontLineH - 4);
    if (m.rowH < fontBaseline + 1)
        m.rowH = fontBaseline + 1;

    int bottomReserve = max(4, m.screenH / 36);
    int usableH = m.screenH - m.topY - bottomReserve;
    m.maxLines = usableH / m.rowH;
    if (m.maxLines < 1) m.maxLines = 1;
    if (m.maxLines > MAX_RENDER_LINES) m.maxLines = MAX_RENDER_LINES;

    m.scrollbarW = max(3, m.screenW / 140);
    m.scrollbarX = m.screenW - m.scrollbarW - 2;

    /*
     * 中文行尾偶发“最后一个字显示不全”的根因不是 UTF-8 被截断，
     * 而是 U8g2 的 getUTF8Width() 返回的是 advance 宽度，部分中文字形右侧
     * 点阵会比 advance 多出 1~数个像素。这里给正文右侧统一留出一个字形安全余量，
     * 让换行提前发生，避免文字贴到滚动条或 Sprite 右边界后被裁掉。
     */
    int rawTextW = m.scrollbarX - m.marginX - 6;
    if (rawTextW < 40) rawTextW = m.screenW - m.marginX * 2;

    /*
     * 正文换行和 CHAOS 乱码必须分开处理：
     * - 正文只保留少量右侧 guard，用来吸收 U8g2 advance width 与真实点阵边界的 1~数像素误差；
     * - CHAOS 使用完整 rawTextW 填充，避免为了正文安全边距把乱码区域压窄。
     *
     * 之前把 guard 做到接近一个字宽，中文不会裁切但视觉上右侧空白太大；
     * 这里改成小像素 guard，真正的防截断交给“整行候选测宽”处理。
     */
    int fontCell = 16;
#ifdef TERMINAL_FONT_CELL_WIDTH
    fontCell = TERMINAL_FONT_CELL_WIDTH;
#endif
    m.rightGuard = max(4, min(6, fontCell / 3 + 1));
    m.textW = rawTextW - m.rightGuard;
    if (m.textW < 40) m.textW = rawTextW;
    m.chaosTextW = rawTextW;

    /*
     * maxCols 只保留给矩阵锁定动画和 CHAOS 背景使用。
     * 注意这里使用 chaosTextW，而不是正文 textW，避免为了防裁切而把乱码区一起压窄。
     */
    m.cellW = max(6, fontCell / 2);
    m.maxCols = m.chaosTextW / m.cellW;

    if (lang == LANG_EN)
        m.maxCols = min(m.maxCols + 8, MAX_GRID_COLS - 1);
    else
        m.maxCols = min(m.maxCols, MAX_GRID_COLS - 1);

    if (m.maxCols < 12) m.maxCols = 12;
    return m;
}

/**
 * 把格式化文本拆进 TextLayout 行缓存。
 * 每行最多 255 字节，超过部分被截断；实际项目指令文本远小于这个上限。
 */
int splitToLines(const char* formatted, char lines[][256])
{
    int lineIdx = 0;
    int bufIdx = 0;
    for (int i = 0; formatted[i] != '\0' && lineIdx < TextLayout::MaxLines; ++i)
    {
        if (formatted[i] == '\n')
        {
            lines[lineIdx][bufIdx] = '\0';
            ++lineIdx;
            bufIdx = 0;
        }
        else
        {
            if (bufIdx < 255) lines[lineIdx][bufIdx++] = formatted[i];
        }
    }

    if (lineIdx < TextLayout::MaxLines && (bufIdx > 0 || lineIdx == 0))
    {
        lines[lineIdx][bufIdx] = '\0';
        ++lineIdx;
    }
    return lineIdx;
}

/**
 * 估算一个 UTF-8 字符在排版网格中占几列。
 * 中文和其他多字节字符占 2 列，ASCII 占 1 列。这个规则和乱码矩阵保持一致。
 */
int gridWidthForChar(const char* s)
{
    int clen = utf8Len(s);
    return (clen > 1) ? 2 : 1;
}

/**
 * 把一个 UTF-8 字符复制到临时 token 中，并返回它的字节数。
 * token 主要用于 HAL_Get_Text_Width_Font() 测量当前字体下的真实像素宽度。
 */
int makeUtf8Token(const char* src, char* token, int tokenCap)
{
    int clen = utf8Len(src);
    if (clen >= tokenCap) clen = tokenCap - 1;
    for (int i = 0; i < clen; ++i) token[i] = src[i];
    token[clen] = '\0';
    return clen;
}

/**
 * 安全追加 token 到格式化输出缓冲区。
 * PrepareLayoutFromRule() 目前提供 2048 字节 formatted 缓冲区，
 * 这里统一做边界检查，避免长指令或英文长单词导致写越界。
 */
bool appendTokenToFormatted(char* out, int& outIdx, int outCap, const char* token, int tokenLen)
{
    if (outIdx + tokenLen >= outCap - 1)
        return false;

    for (int i = 0; i < tokenLen; ++i)
        out[outIdx++] = token[i];
    return true;
}

/**
 * 单字符测宽入口。
 * U8g2 对空格和个别符号可能返回 0，这会让换行引擎错误地认为还能继续追加；
 * 因此这里给异常宽度一个保底值，并把所有换行判断统一走这个函数。
 */
int measureTokenWidth(const char* token, int tokenLen)
{
    if (!token || tokenLen <= 0)
        return 0;

    int w = HAL_Get_Text_Width_Font(token, HAL_FONT_BODY);
    if (w <= 0)
        w = (token[0] == ' ') ? 5 : HAL_Get_Font_Baseline(HAL_FONT_BODY);
    return w;
}

/**
 * 判断当前行追加 token 后是否会越过安全正文宽度。
 * 这里使用“已经收紧后的 m.textW”，不要再让调用者自己额外减 padding，
 * 避免不同动画/完成态的换行策略不一致。
 */
bool wouldOverflowLine(int currentPixelW, int tokenW, int safeTextW)
{
    return currentPixelW > 0 && (currentPixelW + tokenW > safeTextW);
}

/** 帧间让出时间片，避免动画连续刷屏时饿死音频/NFC/BLE 等后台任务。 */
void delayFrame(int ms)
{
    if (ms > 0) delay(ms);
    yield();
}

/**
 * 中文指令换行。
 *
 * 这里使用真实像素宽度换行，而不是旧版“半角列数”换行。
 * 原来的网格算法依赖 TERMINAL_FONT_CELL_WIDTH 估算，换成自定义字体后会过早换行，
 * 导致 428px 宽屏右侧空出一大段。逐字测宽后，指令正文会尽量填满当前正文区域。
 */
void formatChineseToGrid(const char* raw, char* out)
{
    DecoderMetrics m = metrics(LANG_ZH);
    int outIdx = 0;
    const int outCap = 2048;

    /*
     * 中文换行不再简单累加“单字测宽”。
     * 实机上 U8g2 的单字 advance 宽度累加值，和整行真正绘制出来的边界会有细小误差，
     * 行尾刚好贴边时就会出现最后一个中文字右侧被裁。这里每追加一个 UTF-8 字符前，
     * 先把“当前行 + 新字符”组成候选整行，再用整行宽度判断是否换行。
     */
    char currentLine[512] = {0};
    int lineIdx = 0;

    for (int i = 0; raw[i] != '\0';)
    {
        if (raw[i] == '\n')
        {
            if (!appendTokenToFormatted(out, outIdx, outCap, "\n", 1)) break;
            currentLine[0] = '\0';
            lineIdx = 0;
            ++i;
            continue;
        }

        char token[5] = {0};
        int clen = makeUtf8Token(&raw[i], token, sizeof(token));

        char candidate[sizeof(currentLine)] = {0};
        int candIdx = 0;
        for (int k = 0; k < lineIdx && candIdx < (int)sizeof(candidate) - 1; ++k)
            candidate[candIdx++] = currentLine[k];
        for (int k = 0; k < clen && candIdx < (int)sizeof(candidate) - 1; ++k)
            candidate[candIdx++] = token[k];
        candidate[candIdx] = '\0';

        int candidateW = HAL_Get_Text_Width_Font(candidate, HAL_FONT_BODY);
        if (lineIdx > 0 && candidateW > m.textW)
        {
            if (!appendTokenToFormatted(out, outIdx, outCap, "\n", 1)) break;
            currentLine[0] = '\0';
            lineIdx = 0;
        }

        if (!appendTokenToFormatted(out, outIdx, outCap, token, clen)) break;
        if (lineIdx + clen < (int)sizeof(currentLine) - 1)
        {
            for (int k = 0; k < clen; ++k) currentLine[lineIdx++] = token[k];
            currentLine[lineIdx] = '\0';
        }
        i += clen;
    }

    out[outIdx] = '\0';
}


/**
 * 英文指令换行。
 *
 * 英文优先按单词换行，但判断依据同样改为真实像素宽度。
 * 如果某个单词自身超过一整行，再逐字符切断，避免长 token 撑出屏幕。
 */
void appendToCurrentLine(char* line, int& lineIdx, const char* token, int tokenLen)
{
    if (!line || !token || tokenLen <= 0)
        return;

    for (int i = 0; i < tokenLen && lineIdx < 511; ++i)
        line[lineIdx++] = token[i];
    line[lineIdx] = '\0';
}

bool candidateFitsLine(const char* candidate, int safeTextW)
{
    if (!candidate)
        return true;
    return HAL_Get_Text_Width_Font(candidate, HAL_FONT_BODY) <= safeTextW;
}

/**
 * 英文指令换行。
 *
 * 根因说明：之前的英文路径仍在使用“单词宽度 + 单字符宽度累加”。
 * U8g2 的整行 kerning/advance 与逐 token 累加会存在误差，16px 字体下误差更明显，
 * 所以会出现中文已安全、英文尾字母仍贴边被裁的情况。
 *
 * 这里和中文一样，所有换行判断都改成“当前行 + 待加入内容”的整行测宽：
 * - 普通英文按单词换行，不在行尾保留多余空格；
 * - 超长单词才退回逐 UTF-8 字符切分；
 * - 右侧只用 metrics() 提供的小 guard，不再牺牲一整个字宽。
 */
void formatEnglishToGrid(const char* raw, char* out)
{
    DecoderMetrics m = metrics(LANG_EN);
    int outIdx = 0;
    int i = 0;
    const int outCap = 2048;

    char currentLine[512] = {0};
    int lineIdx = 0;

    auto emitNewline = [&]() -> bool {
        if (!appendTokenToFormatted(out, outIdx, outCap, "\n", 1))
            return false;
        currentLine[0] = '\0';
        lineIdx = 0;
        return true;
    };

    auto appendToOutputAndLine = [&](const char* token, int tokenLen) -> bool {
        if (!appendTokenToFormatted(out, outIdx, outCap, token, tokenLen))
            return false;
        appendToCurrentLine(currentLine, lineIdx, token, tokenLen);
        return true;
    };

    while (raw[i] != '\0')
    {
        if (raw[i] == '\n')
        {
            if (!emitNewline()) break;
            ++i;
            continue;
        }

        // 合并连续空格；行首不输出空格，避免空格占用宽度后影响后续测宽。
        if (raw[i] == ' ')
        {
            ++i;
            continue;
        }

        char wordBuf[256] = {0};
        int wordIdx = 0;
        while (raw[i] != '\0' && raw[i] != ' ' && raw[i] != '\n' && wordIdx < (int)sizeof(wordBuf) - 4)
        {
            int clen = utf8Len(&raw[i]);
            for (int b = 0; b < clen; ++b)
                wordBuf[wordIdx++] = raw[i + b];
            i += clen;
        }
        wordBuf[wordIdx] = '\0';
        if (wordIdx <= 0)
            continue;

        bool needSpace = lineIdx > 0;

        char candidate[sizeof(currentLine)] = {0};
        int candIdx = 0;
        for (int k = 0; k < lineIdx && candIdx < (int)sizeof(candidate) - 1; ++k)
            candidate[candIdx++] = currentLine[k];
        if (needSpace && candIdx < (int)sizeof(candidate) - 1)
            candidate[candIdx++] = ' ';
        for (int k = 0; k < wordIdx && candIdx < (int)sizeof(candidate) - 1; ++k)
            candidate[candIdx++] = wordBuf[k];
        candidate[candIdx] = '\0';

        if (lineIdx > 0 && !candidateFitsLine(candidate, m.textW))
        {
            if (!emitNewline()) break;
            needSpace = false;
        }

        // 单词本身能放进一行时，按单词整体输出，避免英文被无意义地拆字母。
        if (HAL_Get_Text_Width_Font(wordBuf, HAL_FONT_BODY) <= m.textW)
        {
            if (needSpace)
            {
                if (!appendToOutputAndLine(" ", 1)) break;
            }
            if (!appendToOutputAndLine(wordBuf, wordIdx)) break;
            continue;
        }

        // 超长单词：逐 UTF-8 字符切分，但每一步仍然用整行候选测宽。
        int wi = 0;
        while (wi < wordIdx)
        {
            char token[5] = {0};
            int clen = makeUtf8Token(&wordBuf[wi], token, sizeof(token));

            char charCandidate[sizeof(currentLine)] = {0};
            int charCandIdx = 0;
            for (int k = 0; k < lineIdx && charCandIdx < (int)sizeof(charCandidate) - 1; ++k)
                charCandidate[charCandIdx++] = currentLine[k];
            if (needSpace && charCandIdx < (int)sizeof(charCandidate) - 1)
                charCandidate[charCandIdx++] = ' ';
            for (int k = 0; k < clen && charCandIdx < (int)sizeof(charCandidate) - 1; ++k)
                charCandidate[charCandIdx++] = token[k];
            charCandidate[charCandIdx] = '\0';

            if (lineIdx > 0 && !candidateFitsLine(charCandidate, m.textW))
            {
                if (!emitNewline()) break;
                needSpace = false;
                continue;
            }

            if (needSpace)
            {
                if (!appendToOutputAndLine(" ", 1)) break;
                needSpace = false;
            }
            if (!appendToOutputAndLine(token, clen)) break;
            wi += clen;
        }
    }

    out[outIdx] = '\0';
}

int countCharsZh(const TextLayout& layout, int drawLines)
{
    int total = 0;
    for (int r = 0; r < drawLines; ++r)
    {
        int i = 0;
        while (layout.lines[r][i] != '\0')
        {
            ++total;
            i += utf8Len(&layout.lines[r][i]);
        }
    }
    return total;
}

int countCharsEn(const TextLayout& layout, int drawLines)
{
    int total = 0;
    for (int r = 0; r < drawLines; ++r)
    {
        int i = 0;
        while (layout.lines[r][i] != '\0')
        {
            ++total;
            i += utf8Len(&layout.lines[r][i]);
        }
    }
    return total;
}

bool isTargetSpaceZh(const TextLayout& layout, int drawLines, int target)
{
    int c = 0;
    for (int r = 0; r < drawLines; ++r)
    {
        int i = 0;
        while (layout.lines[r][i] != '\0')
        {
            if (c == target) return layout.lines[r][i] == ' ';
            ++c;
            i += utf8Len(&layout.lines[r][i]);
        }
    }
    return false;
}

bool isTargetSpaceEn(const TextLayout& layout, int drawLines, int target)
{
    int c = 0;
    for (int r = 0; r < drawLines; ++r)
    {
        int i = 0;
        while (layout.lines[r][i] != '\0')
        {
            if (c == target) return layout.lines[r][i] == ' ';
            ++c;
            i += utf8Len(&layout.lines[r][i]);
        }
    }
    return false;
}

void drawLineFast(const DecoderMetrics& m, int row, const char* text, uint16_t color)
{
    HAL_Screen_ShowChineseLine_Color(m.marginX, m.topY + row * m.rowH, text, color);
}

int contentStartYFor(const DecoderMetrics& m, int actualLines)
{
    /*
     * 完成态和默认矩阵动画共用同一套 7 行左右的解码网格。
     *
     * 之前完成态使用“像素块垂直居中”，而 CHAOS/默认解码使用 m.topY + row * rowH 的
     * 乱码行网格，结果真实指令会落在两行乱码之间，看起来像动画结束后又切到另一套布局。
     * 这里改成：短指令仍然视觉居中，但只落在解码网格的整行上。
     * 这样 CHAOS、默认解码、DONE 三个阶段的 baseline 是同一套坐标。
     */
    if (actualLines <= 0 || actualLines > m.maxLines)
        return m.topY;

    int startRow = (m.maxLines - actualLines) / 2;
    if (startRow < 0) startRow = 0;
    return m.topY + startRow * m.rowH;
}

int measureSpaces(int count)
{
    if (count <= 0) return 0;
    if (count > 96) count = 96;

    char spaces[100];
    for (int i = 0; i < count; ++i) spaces[i] = ' ';
    spaces[count] = '\0';

    int w = HAL_Get_Text_Width_Font(spaces, HAL_FONT_BODY);
    if (w <= 0)
        w = count * max(4, HAL_Get_Font_Baseline(HAL_FONT_BODY) / 2);
    return w;
}

int centeredPadSpacesFor(const DecoderMetrics& m, const char* text, int lineW)
{
    if (!text) text = "";
    if (lineW <= 0)
        lineW = HAL_Get_Text_Width_Font(text, HAL_FONT_BODY);

    if (lineW >= m.textW)
        return 0;

    int targetCenter = m.marginX + m.textW / 2;
    int bestPad = 0;
    int bestErr = 0x3fffffff;
    int maxPad = min(80, max(0, m.maxCols - 1));

    for (int pad = 0; pad <= maxPad; ++pad)
    {
        int x = m.marginX + measureSpaces(pad);
        if (x + lineW > m.marginX + m.textW)
            break;

        int center = x + lineW / 2;
        int err = abs(center - targetCenter);
        if (err < bestErr)
        {
            bestErr = err;
            bestPad = pad;
        }
    }

    return bestPad;
}

void buildPaddedLineForGrid(const DecoderMetrics& m, const char* text, char* out, int outCap)
{
    if (!out || outCap <= 0) return;
    if (!text) text = "";

    int lineW = HAL_Get_Text_Width_Font(text, HAL_FONT_BODY);
    int padSpaces = centeredPadSpacesFor(m, text, lineW);

    int idx = 0;
    for (int i = 0; i < padSpaces && idx < outCap - 1; ++i)
        out[idx++] = ' ';
    for (int i = 0; text[i] != '\0' && idx < outCap - 1; ++i)
        out[idx++] = text[i];
    out[idx] = '\0';
}

int centeredLineXFor(const DecoderMetrics& m, const char* text, int* outWidth = nullptr)
{
    int lineW = HAL_Get_Text_Width_Font(text ? text : "", HAL_FONT_BODY);
    if (outWidth) *outWidth = lineW;

    int padSpaces = centeredPadSpacesFor(m, text, lineW);
    int x = m.marginX + measureSpaces(padSpaces);

    int rightLimit = m.marginX + m.textW;
    if (lineW > m.textW || x + lineW > rightLimit)
        x = m.marginX;
    return x;
}

void updateLayoutAlignment(TextLayout& layout)
{
    DecoderMetrics m = metrics(layout.lang);
    layout.contentStartY = contentStartYFor(m, layout.actualLines);

    for (int i = 0; i < TextLayout::MaxLines; ++i)
    {
        layout.lineW[i] = 0;
        layout.lineX[i] = m.marginX;
    }

    for (int i = 0; i < layout.actualLines && i < TextLayout::MaxLines; ++i)
        layout.lineX[i] = centeredLineXFor(m, layout.lines[i], &layout.lineW[i]);
}

int visualLineY(const DecoderMetrics& m, const TextLayout& layout, int visualRow)
{
    int baseY = (layout.actualLines <= m.maxLines) ? layout.contentStartY : m.topY;
    return baseY + visualRow * m.rowH;
}

void drawContentLineFast(const DecoderMetrics& m, const TextLayout& layout, int lineIndex, int visualRow, const char* text, uint16_t color)
{
    int x = m.marginX;
    if (lineIndex >= 0 && lineIndex < layout.actualLines && lineIndex < TextLayout::MaxLines)
        x = layout.lineX[lineIndex];
    HAL_Screen_ShowChineseLine_Color(x, visualLineY(m, layout, visualRow), text, color);
}

void drawLine(int row, const char* text, const TextLayout& layout)
{
    DecoderMetrics m = metrics(layout.lang);
    drawContentLineFast(m, layout, row, row, text, layout.color);
}

void drawLineWithColor(int row, const char* text, SystemLang_t lang, uint16_t color)
{
    DecoderMetrics m = metrics(lang);
    int x = centeredLineXFor(m, text);
    HAL_Screen_ShowChineseLine_Color(x, contentStartYFor(m, row + 1) + row * m.rowH, text, color);
}


/**
 * 绘制完成态内容到当前 Sprite，但不主动 push。
 *
 * 默认“全屏矩阵解码”动画最后一帧原本会把真实指令留在左上角，
 * AppPrescript 进入 DONE 后再调用 DrawDoneFrame()，于是出现左上角到居中的瞬移。
 * 这里把完成态绘制抽成内部函数，让矩阵动画在最后一帧直接绘制同一套居中完成态，
 * 这样动画结束和 DONE 状态看到的是同一张画面，不会再跳位置。
 */
void drawDoneFrameToSprite(const TextLayout& layout, int scrollOffset)
{
    DecoderMetrics m = metrics(layout.lang);
    HAL_Sprite_Clear();

    int maxVis = m.maxLines;
    int remain = layout.actualLines - scrollOffset;
    if (remain < 0) remain = 0;
    int drawCount = (remain > maxVis) ? maxVis : remain;

    for (int i = 0; i < drawCount; ++i)
    {
        int r = scrollOffset + i;
        drawContentLineFast(m, layout, r, i, layout.lines[r], layout.color);
    }

    if (layout.actualLines > maxVis)
    {
        int maxOffset = layout.actualLines - maxVis;
        int trackH = maxVis * m.rowH;
        int barH = trackH * maxVis / layout.actualLines;
        if (barH < 6) barH = 6;
        int barY = m.topY + (trackH - barH) * scrollOffset / maxOffset;

        HAL_Fill_Rect(m.scrollbarX, m.topY, m.scrollbarW, trackH, UITheme::COLOR_DARK);
        HAL_Fill_Rect(m.scrollbarX, barY, m.scrollbarW, barH, 1);
    }
}

void appendGlitchForChar(char* out, int& idx, int charLen, bool allowChinese)
{
    if (allowChinese && charLen > 1)
    {
        if (g_glitchPool && random(100) < 40)
        {
            int p = random(CACHE_SIZE);
            out[idx++] = g_glitchPool[p][0];
            out[idx++] = g_glitchPool[p][1];
            out[idx++] = g_glitchPool[p][2];
        }
        else
        {
            out[idx++] = 33 + random(94);
            out[idx++] = 33 + random(94);
        }
    }
    else
    {
        out[idx++] = 33 + random(94);
    }
}

void playCursor(TextLayout& layout, int drawLines, ProcedureTick cb)
{
    DecoderMetrics m = metrics(layout.lang);
    int totalChars = (layout.lang == LANG_ZH) ? countCharsZh(layout, drawLines) : countCharsEn(layout, drawLines);

    for (int frame = 0; frame <= totalChars; ++frame)
    {
        HAL_Sprite_Clear();
        int currentChar = 0;
        for (int r = 0; r < drawLines; ++r)
        {
            char printBuf[256] = {0};
            int bufIdx = 0;
            int i = 0;
            while (layout.lines[r][i] != '\0')
            {
                int clen = utf8Len(&layout.lines[r][i]);
                if (currentChar < frame)
                {
                    for (int b = 0; b < clen; ++b) printBuf[bufIdx++] = layout.lines[r][i + b];
                }
                else if (currentChar == frame)
                {
                    printBuf[bufIdx] = '\0';
                    drawLine(r, printBuf, layout);

                    // 光标动画：在当前待解码字符位置画一个短矩形，尺寸随当前字体行高放大。
                    int baseX = (r < layout.actualLines) ? layout.lineX[r] : m.marginX;
                    int cursorX = baseX + HAL_Get_Text_Width_Font(printBuf, HAL_FONT_BODY);
                    int cursorW = (clen > 1) ? max(12, m.cellW * 2) : max(7, m.cellW);
                    int cursorH = max(12, HAL_Get_Font_Line_Height(HAL_FONT_BODY) - 4);
                    HAL_Fill_Rect(cursorX, visualLineY(m, layout, r) + 2, cursorW, cursorH, 1);
                }
                ++currentChar;
                i += clen;
            }
            if (bufIdx > 0 && currentChar <= frame)
            {
                printBuf[bufIdx] = '\0';
                drawLine(r, printBuf, layout);
            }
        }
        HAL_Screen_Update();
        if (frame < totalChars)
        {
            procedure(cb);
            delay(ANIM2_SPEED_DELAY);
        }
    }
}

void playGlitchOneByOne(TextLayout& layout, int drawLines, ProcedureTick cb)
{
    int totalChars = (layout.lang == LANG_ZH) ? countCharsZh(layout, drawLines) : countCharsEn(layout, drawLines);
    for (int target = 0; target <= totalChars; ++target)
    {
        bool isSpace = (layout.lang == LANG_ZH)
            ? ((target < totalChars) ? isTargetSpaceZh(layout, drawLines, target) : false)
            : ((target < totalChars) ? isTargetSpaceEn(layout, drawLines, target) : false);

        int frames = (isSpace || target == totalChars) ? 1 : ANIM3_GLITCH_COUNT;
        for (int f = 0; f < frames; ++f)
        {
            HAL_Sprite_Clear();
            int currentChar = 0;
            for (int r = 0; r < drawLines; ++r)
            {
                char printBuf[256] = {0};
                int bufIdx = 0;
                int i = 0;
                while (layout.lines[r][i] != '\0')
                {
                    int clen = utf8Len(&layout.lines[r][i]);
                    if (currentChar < target)
                    {
                        for (int b = 0; b < clen; ++b) printBuf[bufIdx++] = layout.lines[r][i + b];
                    }
                    else if (currentChar == target && target < totalChars)
                    {
                        if (isSpace) printBuf[bufIdx++] = ' ';
                        else appendGlitchForChar(printBuf, bufIdx, clen, layout.lang == LANG_ZH);
                    }
                    ++currentChar;
                    i += clen;
                }
                if (bufIdx > 0)
                {
                    printBuf[bufIdx] = '\0';
                    drawLine(r, printBuf, layout);
                }
            }
            HAL_Screen_Update();
            if (target < totalChars && !isSpace)
            {
                procedure(cb);
                delay(ANIM3_GLITCH_DELAY);
            }
        }
    }
}

void playGlobalWave(TextLayout& layout, int drawLines, ProcedureTick cb)
{
    int totalChars = (layout.lang == LANG_ZH) ? countCharsZh(layout, drawLines) : countCharsEn(layout, drawLines);
    int totalFrames = totalChars + ANIM4_BASE_FRAMES;
    for (int frame = 0; frame <= totalFrames; ++frame)
    {
        HAL_Sprite_Clear();
        int currentChar = 0;
        for (int r = 0; r < drawLines; ++r)
        {
            char printBuf[256] = {0};
            int bufIdx = 0;
            int i = 0;
            while (layout.lines[r][i] != '\0')
            {
                int clen = utf8Len(&layout.lines[r][i]);
                int resolveFrame = currentChar + ANIM4_BASE_FRAMES;
                if (frame >= resolveFrame)
                {
                    for (int b = 0; b < clen; ++b) printBuf[bufIdx++] = layout.lines[r][i + b];
                }
                else
                {
                    if (layout.lines[r][i] == ' ') printBuf[bufIdx++] = ' ';
                    else appendGlitchForChar(printBuf, bufIdx, clen, layout.lang == LANG_ZH);
                }
                ++currentChar;
                i += clen;
            }
            if (bufIdx > 0)
            {
                printBuf[bufIdx] = '\0';
                drawLine(r, printBuf, layout);
            }
        }
        HAL_Screen_Update();
        if (frame < totalFrames)
        {
            procedure(cb);
            delay(ANIM4_DELAY);
        }
    }
}

void buildMatrixBackgroundRow(char* rowBuf, int bufCap, SystemLang_t lang, int maxGridW)
{
    int bufIdx = 0;
    int gridW = 0;

    while (bufIdx < bufCap - 4 && gridW < maxGridW)
    {
        if (g_glitchPool && lang == LANG_ZH && random(100) < 14 && gridW <= maxGridW - 2)
        {
            int p = random(CACHE_SIZE);
            rowBuf[bufIdx++] = g_glitchPool[p][0];
            rowBuf[bufIdx++] = g_glitchPool[p][1];
            rowBuf[bufIdx++] = g_glitchPool[p][2];
            gridW += 2;
        }
        else
        {
            rowBuf[bufIdx++] = 33 + random(94);
            gridW += 1;
        }
    }
    rowBuf[bufIdx] = '\0';
}

void playMatrixLock(TextLayout& layout, int drawLines, ProcedureTick cb)
{
    DecoderMetrics m = metrics(layout.lang);

    /*
     * 矩阵解码的 lucky 表（约 1.9 KiB）仅在本动画期间使用，临时从 PSRAM 申请、结束即释，
     * 避免常驻内部 DRAM 也避免占满主循环栈；申请失败时安全退回立即锁定。
     */
    auto *matrixLucky = reinterpret_cast<uint8_t (*)[MAX_GRID_COLS]>(
        heap_caps_malloc_prefer(sizeof(uint8_t) * MAX_RENDER_LINES * MAX_GRID_COLS, 2,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT));
    if (!matrixLucky)
    {
        drawDoneFrameToSprite(layout, 0);
        HAL_Screen_Update();
        return;
    }

    for (int r = 0; r < m.maxLines; ++r)
        for (int c = 0; c < m.maxCols; ++c)
            matrixLucky[r][c] = random(11) + 2;

    int startVisualRow = 0;
    if (layout.actualLines > 0 && layout.actualLines <= m.maxLines)
    {
        startVisualRow = (m.maxLines - layout.actualLines) / 2;
        if (startVisualRow < 0) startVisualRow = 0;
    }

    for (int frame = 0; frame < ANIM1_FRAMES; ++frame)
    {
        bool allLocked = true;
        HAL_Sprite_Clear();

        for (int r = 0; r < m.maxLines; ++r)
        {
            char targetLine[CHAOS_ROW_BUFFER_BYTES] = {0};
            int lineIndex = r - startVisualRow;
            bool hasTargetLine = (lineIndex >= 0 && lineIndex < drawLines && lineIndex < layout.actualLines);
            if (hasTargetLine)
                buildPaddedLineForGrid(m, layout.lines[lineIndex], targetLine, sizeof(targetLine));

            char rowBuf[CHAOS_ROW_BUFFER_BYTES];
            int bufIdx = 0;
            int currentW = 0;
            int byteIdx = 0;

            // 目标串：前置空格、真实指令、以及行内空白都使用同一个 lucky 表逐格解码。
            while (hasTargetLine && targetLine[byteIdx] != '\0' &&
                   currentW < m.maxCols - 1 &&
                   bufIdx < (int)sizeof(rowBuf) - 4)
            {
                int clen = utf8Len(&targetLine[byteIdx]);
                int cw = gridWidthForChar(&targetLine[byteIdx]);
                int luckCol = currentW;
                if (luckCol >= MAX_GRID_COLS) luckCol = MAX_GRID_COLS - 1;

                if (frame >= matrixLucky[r][luckCol])
                {
                    for (int b = 0; b < clen && bufIdx < (int)sizeof(rowBuf) - 1; ++b)
                        rowBuf[bufIdx++] = targetLine[byteIdx + b];
                }
                else
                {
                    allLocked = false;
                    appendGlitchForChar(rowBuf, bufIdx, clen, layout.lang == LANG_ZH);
                }

                currentW += cw;
                byteIdx += clen;
            }

            // 目标串之后，以及没有目标串的行，继续按旧默认动画从乱码解码为空白。
            while (currentW < m.maxCols - 1 && bufIdx < (int)sizeof(rowBuf) - 4)
            {
                int luckCol = currentW;
                if (luckCol >= MAX_GRID_COLS) luckCol = MAX_GRID_COLS - 1;

                if (frame < matrixLucky[r][luckCol])
                {
                    allLocked = false;
                    if (g_glitchPool && layout.lang == LANG_ZH && random(100) < 40 && currentW <= m.maxCols - 2)
                    {
                        int p = random(CACHE_SIZE);
                        rowBuf[bufIdx++] = g_glitchPool[p][0];
                        rowBuf[bufIdx++] = g_glitchPool[p][1];
                        rowBuf[bufIdx++] = g_glitchPool[p][2];
                        currentW += 2;
                    }
                    else
                    {
                        rowBuf[bufIdx++] = 33 + random(94);
                        currentW += 1;
                    }
                }
                else
                {
                    rowBuf[bufIdx++] = ' ';
                    currentW += 1;
                }
            }

            rowBuf[bufIdx] = '\0';
            if (bufIdx > 0)
                drawLineFast(m, r, rowBuf, layout.color);
        }

        HAL_Screen_Update();
        if (!allLocked) procedure(cb);
        if (allLocked) break;
        delayFrame(ANIM1_DELAY);
    }

    heap_caps_free(matrixLucky);
}


} // namespace

void InitGlitchPool()
{
    if (!ensureGlitchPool())
        return;
    int totalChars = strlen(GLOBAL_CHINESE_DICT) / 3;
    for (int i = 0; i < CACHE_SIZE; ++i)
    {
        int pick = random(totalChars) * 3;
        g_glitchPool[i][0] = GLOBAL_CHINESE_DICT[pick];
        g_glitchPool[i][1] = GLOBAL_CHINESE_DICT[pick + 1];
        g_glitchPool[i][2] = GLOBAL_CHINESE_DICT[pick + 2];
        g_glitchPool[i][3] = '\0';
    }
}

uint32_t DecodeOverlayAnimator::frameIntervalMs() const
{
    if (decode_style_ == 1)
        return ANIM2_SPEED_DELAY;
    if (decode_style_ == 2)
        return ANIM3_GLITCH_DELAY;
    if (decode_style_ == 3)
        return ANIM4_DELAY;
    return ANIM1_DELAY;
}

int DecodeOverlayAnimator::finalFrameIndex() const
{
    if (decode_style_ == 1)
        return total_chars_;
    if (decode_style_ == 2)
        return total_chars_ * ANIM3_GLITCH_COUNT;
    if (decode_style_ == 3)
        return total_chars_ + ANIM4_BASE_FRAMES;
    return ANIM1_FRAMES - 1;
}

void DecodeOverlayAnimator::begin(const TextLayout &layout, int firstLine, int lineCount,
                                  int decodeStyle, uint32_t nowMs)
{
    for (int row = 0; row < MaxPageLines; ++row)
    {
        target_[row][0] = '\0';
        frame_text_[row][0] = '\0';
        line_x_[row] = 0;
        line_y_[row] = 0;
    }
    line_count_ = 0;
    total_chars_ = 0;
    frame_index_ = 0;
    cursor_line_ = 0;
    cursor_x_ = 0;
    cursor_width_ = 0;
    cursor_visible_ = false;
    active_ = false;
    running_ = false;

    if (firstLine < 0 || firstLine >= layout.actualLines || firstLine >= TextLayout::MaxLines)
        return;

    /*
     * 页面固定最多两行；不足两行时按实际剩余行数钳制。动画对象复制当前页文本，
     * 避免 App 切换下一句话并重用 TextLayout 后留下悬空指针。
     */
    const int requestedLines = constrain(lineCount, 1, MaxPageLines);
    line_count_ = min(requestedLines, min(layout.actualLines - firstLine,
                                          TextLayout::MaxLines - firstLine));
    lang_ = layout.lang;
    color_ = layout.color;
    decode_style_ = constrain(decodeStyle, 0, 3);

    DecoderMetrics m = metrics(lang_);
    const int firstLineY = contentStartYFor(m, 1);
    for (int row = 0; row < line_count_; ++row)
    {
        const int sourceLine = firstLine + row;
        strncpy(target_[row], layout.lines[sourceLine], TEXT_BYTES - 1);
        target_[row][TEXT_BYTES - 1] = '\0';
        line_x_[row] = centeredLineXFor(m, target_[row]);

        /*
         * 第一行永远使用原单行的中线坐标，第二行只向下移动一个 rowH。
         * 不能使用 layout.contentStartY：它会按总行数垂直居中，从而把第一行向上推。
         */
        line_y_[row] = firstLineY + row * m.rowH;

        int lineCharacters = 0;
        for (int byteIndex = 0;
             target_[row][byteIndex] != '\0' &&
             lineCharacters < MAX_CHARACTERS_PER_LINE &&
             total_chars_ < MAX_TOTAL_CHARACTERS;)
        {
            matrix_lucky_[total_chars_] = (uint8_t)random(2, max(3, ANIM1_FRAMES - 2));
            ++lineCharacters;
            ++total_chars_;
            byteIndex += utf8Len(&target_[row][byteIndex]);
        }
    }

    next_frame_ms_ = nowMs + frameIntervalMs();
    active_ = line_count_ > 0;
    running_ = total_chars_ > 0;
    rebuildFrame();
}

bool DecodeOverlayAnimator::update(uint32_t nowMs)
{
    if (!active_ || !running_ || (int32_t)(nowMs - next_frame_ms_) < 0)
        return false;

    const uint32_t interval = frameIntervalMs();
    const int finalFrame = finalFrameIndex();

    /*
     * 主循环偶尔会被文件系统或整屏 QSPI 刷新拖慢。这里允许一次追赶至多四帧，
     * 既避免动画永久落后，也不让一次 update() 跳过整句而失去刷新过程。
     */
    int catchUp = 0;
    do
    {
        if (frame_index_ < finalFrame)
            ++frame_index_;
        next_frame_ms_ += interval;
        ++catchUp;
    } while (frame_index_ < finalFrame &&
             (int32_t)(nowMs - next_frame_ms_) >= 0 &&
             catchUp < 4);

    if (frame_index_ >= finalFrame)
        running_ = false;

    rebuildFrame();
    return true;
}

void DecodeOverlayAnimator::rebuildFrame()
{
    for (int row = 0; row < MaxPageLines; ++row)
        frame_text_[row][0] = '\0';
    cursor_visible_ = false;
    cursor_line_ = 0;
    cursor_x_ = line_count_ > 0 ? line_x_[0] : 0;
    cursor_width_ = 0;

    if (!active_)
        return;
    if (!running_)
    {
        for (int row = 0; row < line_count_; ++row)
        {
            strncpy(frame_text_[row], target_[row], FRAME_BYTES - 1);
            frame_text_[row][FRAME_BYTES - 1] = '\0';
        }
        return;
    }

    int globalCharIndex = 0;
    const int glitchTarget = decode_style_ == 2 ? frame_index_ / ANIM3_GLITCH_COUNT : -1;
    for (int row = 0; row < line_count_; ++row)
    {
        int outIndex = 0;
        int byteIndex = 0;
        int lineCharIndex = 0;
        while (target_[row][byteIndex] != '\0' &&
               lineCharIndex < MAX_CHARACTERS_PER_LINE &&
               globalCharIndex < MAX_TOTAL_CHARACTERS &&
               outIndex < FRAME_BYTES - 5)
        {
            const int charLen = utf8Len(&target_[row][byteIndex]);
            bool copyTarget = false;
            bool drawGlitch = false;

            if (decode_style_ == 0)
            {
                copyTarget = frame_index_ >= matrix_lucky_[globalCharIndex];
                drawGlitch = !copyTarget;
            }
            else if (decode_style_ == 1)
            {
                copyTarget = globalCharIndex < frame_index_;
            }
            else if (decode_style_ == 2)
            {
                copyTarget = globalCharIndex < glitchTarget;
                drawGlitch = globalCharIndex == glitchTarget;
            }
            else
            {
                copyTarget = frame_index_ >= globalCharIndex + ANIM4_BASE_FRAMES;
                drawGlitch = !copyTarget;
            }

            if (copyTarget)
            {
                for (int b = 0; b < charLen && outIndex < FRAME_BYTES - 1; ++b)
                    frame_text_[row][outIndex++] = target_[row][byteIndex + b];
            }
            else if (drawGlitch)
            {
                if (target_[row][byteIndex] == ' ')
                    frame_text_[row][outIndex++] = ' ';
                else
                    appendGlitchForChar(frame_text_[row], outIndex, charLen, lang_ == LANG_ZH);
            }

            if (decode_style_ == 1 && globalCharIndex == frame_index_)
            {
                cursor_visible_ = true;
                cursor_line_ = row;
                frame_text_[row][outIndex] = '\0';
                cursor_x_ = line_x_[row] +
                            HAL_Get_Text_Width_Font(frame_text_[row], HAL_FONT_BODY);
                cursor_width_ = charLen > 1 ? 14 : 8;
            }

            ++lineCharIndex;
            ++globalCharIndex;
            byteIndex += charLen;
        }
        frame_text_[row][outIndex] = '\0';
    }
}

void DecodeOverlayAnimator::drawOverlay() const
{
    if (!active_)
        return;

    /*
     * HAL 字体已经使用透明模式，海应用只需要绘制一次彩色正文。
     * 不再叠加黑色偏移阴影：小字号中文字形密度高，偏移副本会在实机上露出成块状黑边，
     * 反而遮挡海面细节。可读性由段落颜色本身保证，不在通用动画器里绘制背景板。
     */
    for (int row = 0; row < line_count_; ++row)
    {
        if (frame_text_[row][0] != '\0')
            HAL_Screen_ShowChineseLine_Color(line_x_[row], line_y_[row], frame_text_[row], color_);
    }

    if (cursor_visible_)
    {
        const int cursorHeight = max(12, HAL_Get_Font_Line_Height(HAL_FONT_BODY) - 4);
        HAL_Fill_Rect(cursor_x_, line_y_[cursor_line_] + 2, cursor_width_, cursorHeight, color_);
    }
}

void DecodeOverlayAnimator::finishImmediately()
{
    if (!active_)
        return;
    frame_index_ = finalFrameIndex();
    running_ = false;
    rebuildFrame();
}

void PrepareLayoutFromRule(const char* rule, SystemLang_t lang, uint16_t color, TextLayout& out)
{
    out.lang = lang;
    out.color = color;
    out.actualLines = 0;
    out.contentStartY = 0;
    for (int i = 0; i < TextLayout::MaxLines; ++i)
    {
        out.lines[i][0] = '\0';
        out.lineW[i] = 0;
        out.lineX[i] = 0;
    }

    // 排版暂存区（1 KiB raw + 2 KiB formatted）仅在单次排版期间使用，临时从 PSRAM 申请、立即释放。
    constexpr size_t RAW_BYTES = 1024;
    constexpr size_t FORMATTED_BYTES = 2048;
    char *scratch = static_cast<char *>(
        heap_caps_malloc_prefer(RAW_BYTES + FORMATTED_BYTES, 2,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT));
    if (!scratch)
        return;

    char *raw = scratch;
    char *formatted = scratch + RAW_BYTES;

    if (!rule) rule = "";
    snprintf(raw, RAW_BYTES, "_%s_", rule);
    raw[RAW_BYTES - 1] = '\0';
    formatted[0] = '\0';

    if (lang == LANG_ZH) formatChineseToGrid(raw, formatted);
    else formatEnglishToGrid(raw, formatted);
    out.actualLines = splitToLines(formatted, out.lines);
    heap_caps_free(scratch);

    // 排版完成后统一计算每行最终 x 和短文本垂直居中位置。
    // 动画阶段复用这些坐标，避免乱码字符宽度变化导致文本左右抖动。
    updateLayoutAlignment(out);
}

bool appendChaosTokenByGrid(char* rowBuf, int& bufIdx, int bufCap, int& gridW, const char* token, int tokenLen, int tokenGridW, int maxGridW)
{
    if (!token || tokenLen <= 0 || bufIdx + tokenLen >= bufCap)
        return false;
    if (gridW > 0 && gridW + tokenGridW > maxGridW)
        return false;

    for (int i = 0; i < tokenLen; ++i)
        rowBuf[bufIdx++] = token[i];
    gridW += tokenGridW;
    return true;
}

void buildChaosRowByGrid(char* rowBuf, int bufCap, SystemLang_t lang, int maxGridW)
{
    int bufIdx = 0;
    int gridW = 0;

    /*
     * CHAOS 卡顿的根因不是字体“错”，而是每帧绘制大量 U8g2 glyph。
     * 这里保留整屏乱码刷新方式，但行生成不再逐 token 调 U8g2 测宽，
     * 只按轻量网格填充，并控制中文乱码比例，避免生成阶段额外拖慢动画。
     */
    while (bufIdx < bufCap - 4)
    {
        // 乱码态保留少量中文文书残片，但不要让每行堆满中文大字模。
        if (g_glitchPool && lang == LANG_ZH && random(100) < 18 && gridW <= maxGridW - 2)
        {
            int pick = random(CACHE_SIZE);
            if (!appendChaosTokenByGrid(rowBuf, bufIdx, bufCap, gridW, g_glitchPool[pick], 3, 2, maxGridW))
                break;
        }
        else
        {
            char ascii[2] = {(char)(33 + random(94)), '\0'};
            if (!appendChaosTokenByGrid(rowBuf, bufIdx, bufCap, gridW, ascii, 1, 1, maxGridW))
                break;
        }
    }

    rowBuf[bufIdx] = '\0';
}

void DrawChaosFrame(SystemLang_t lang, uint16_t color)
{
    DecoderMetrics m = metrics(lang);

    /*
     * 按你的反馈，撤回“首帧铺满、后续局部扰动”的局部刷新方案。
     * 该方案会让 CHAOS 视觉节奏和原先不同，也可能因为局部区域推送/清除导致残影或不一致。
     * 当前恢复为每帧完整生成并刷新乱码屏；后续性能优化只从声音异步化、乱码字形缓存、
     * 或降低 glyph 绘制成本入手，不再用局部扰动替代整屏乱码感。
     */
    HAL_Sprite_Clear();

    for (int row = 0; row < m.maxLines; ++row)
    {
        char rowBuf[CHAOS_ROW_BUFFER_BYTES];
        buildChaosRowByGrid(rowBuf, sizeof(rowBuf), lang, m.maxCols);
        drawLineFast(m, row, rowBuf, color);
    }

    HAL_Screen_Update();
}

void DrawDoneFrame(const TextLayout& layout, int scrollOffset)
{
    drawDoneFrameToSprite(layout, scrollOffset);
    HAL_Screen_Update();
}

void PlayDecodeSequence(TextLayout& layout, int decodeStyle, ProcedureTick cb)
{
    int drawLines = layout.actualLines;
    int maxVis = MaxVisibleLines(layout.lang);
    if (drawLines > maxVis) drawLines = maxVis;

    if (decodeStyle == 1) playCursor(layout, drawLines, cb);
    else if (decodeStyle == 2) playGlitchOneByOne(layout, drawLines, cb);
    else if (decodeStyle == 3) playGlobalWave(layout, drawLines, cb);
    else playMatrixLock(layout, drawLines, cb);
}

int MaxVisibleLines(SystemLang_t lang)
{
    return metrics(lang).maxLines;
}

} // namespace UIPrescript
