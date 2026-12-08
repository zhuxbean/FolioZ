#pragma once
// ImgPipe：二期图像处理管线（纯像素层，无 GUI/Win32 依赖，进 uvzcore 供原生测试）。
// 架构落点：解码 -> 处理管线 -> 显示/导出。全部处理非破坏性（作用于像素副本），
// 参数可序列化（缓存键 + 按书预设存储共用同一串）。
// 像素格式：32bpp 0xAARRGGBB（与 WIC 32bppBGRA 的内存布局一致，行主序、自上而下）。
#include <cstdint>
#include <string>
#include <vector>

struct PixImage {
    int w = 0, h = 0;
    std::vector<uint32_t> px; // 大小 w*h
    bool Empty() const { return w <= 0 || h <= 0 || px.size() != static_cast<size_t>(w) * h; }
    uint32_t& At(int x, int y) { return px[static_cast<size_t>(y) * w + x]; }
    uint32_t At(int x, int y) const { return px[static_cast<size_t>(y) * w + x]; }
};

// 亮度（整数近似 Rec.601）：(R*77 + G*150 + B*29) >> 8
inline uint8_t GrayOf(uint32_t c) {
    return static_cast<uint8_t>(((c >> 16 & 0xFF) * 77 + (c >> 8 & 0xFF) * 150 + (c & 0xFF) * 29) >> 8);
}
inline uint32_t MakeRGB(int r, int g, int b, int a = 255) {
    return (static_cast<uint32_t>(a & 0xFF) << 24) | (static_cast<uint32_t>(r & 0xFF) << 16) |
           (static_cast<uint32_t>(g & 0xFF) << 8) | static_cast<uint32_t>(b & 0xFF);
}

// ---------- 手动色调级参数（v1.6.1 分支新增：色阶＋曲线） ----------
// 通道序：0=亮度 1=R 2=G 3=B。两级均为手动级：参数恒等时整级跳过，
// 输出与未加级前逐像素一致；执行时全强度，不走图像区保护回混。
struct LevelsParams {
    int inBlack = 0;    // 输入黑场 0..254
    int inWhite = 255;  // 输入白场 inBlack+1..255
    int gamma100 = 100; // 伽马 ×100（10..999，即 0.10..9.99）
    int outBlack = 0;   // 输出黑场 0..255
    int outWhite = 255; // 输出白场 0..255
    bool IsIdentity() const {
        return inBlack == 0 && inWhite == 255 && gamma100 == 100 && outBlack == 0 &&
               outWhite == 255;
    }
    bool operator==(const LevelsParams& o) const {
        return inBlack == o.inBlack && inWhite == o.inWhite && gamma100 == o.gamma100 &&
               outBlack == o.outBlack && outWhite == o.outWhite;
    }
    bool operator!=(const LevelsParams& o) const { return !(*this == o); }
};

struct CurvePoint {
    uint8_t x = 0, y = 0;
    bool operator==(const CurvePoint& o) const { return x == o.x && y == o.y; }
    bool operator!=(const CurvePoint& o) const { return !(*this == o); }
};
// 曲线点列口径：空 = 恒等（对角线）；非空时 x 严格递增且含 x=0 与
// x=255 两端点（编辑器维护此不变量；BuildCurveLut 对不合口径的输入
// 做防御性整理：排序、去重、缺端点时以最近端点值平延补齐）。
bool CurveIsIdentity(const std::vector<CurvePoint>& pts);
// 点列规范化（排序、x 去重后者胜、缺端点平延补齐）；空输入返回
// {(0,0),(255,255)}。BuildCurveLut 与曲线编辑器共用同一口径。
std::vector<CurvePoint> NormalizeCurvePoints(const std::vector<CurvePoint>& pts);

// ---------- 管线参数 ----------
struct PipeParams {
    bool illum = false;      // 照度修正
    int illumStrength = 100; // 0..100（%）
    bool deskew = false;     // 自动纠斜（用分析测角）
    int deskewManual100 = 0; // 手动微调角 ×100（-500..500，即 ±5.00°，正 = 顺时针补正）
    bool dewarp = false;     // 曲面展平（v1.4.0 实验，可选开关：用分析估得的纵向位移场把弯曲文字行拉直）
    int dewarpStrength = 100; // 展平强度 0..100（%）
    bool crop = false;       // 自动裁边（含去黑边）
    int cropMarginPct = 2;   // 内容框外保留边距，%（按页宽/高各取）0..20
    bool despeckle = false;  // 去噪点
    int despeckleSize = 4;   // 抹除的最大连通域面积（工作像素）1..32
    bool sharpen = false;    // 锐化（二值化开启时自动跳过；实现已换引导滤波细节层，见 SharpenGuided）
    int usmAmount = 60;      // 0..200（%）：锐化总强度（细带/中带增益由此映射）
    int usmRadius = 2;       // 1..6（细带引导滤波半径；中带半径由此派生）
    bool clahe = false;      // CLAHE 局部对比（仅亮度，与原图混合；二值化开启时自动跳过）
    int claheClip10 = 20;    // CLAHE clip 上限 ×10（15..25，即 1.5..2.5）
    bool descreen = false;   // 去网纹（网屏照片/插图页：强平滑杀网点频率）
    bool ink = false;        // 墨色加深（黑点校正＋白点收紧；仅亮度；二值化开启时自动跳过，同 CLAHE 口径）
    int inkStrength = 70;    // 墨色加深强度 0..100（%）
    bool binarize = false;   // 自适应二值化
    int binWindow = 25;      // 局部窗口边长（奇数，内部强制）
    int binOffset = 12;      // 阈值 = 局部均值 - offset
    // 二值化方法（v1.6.1 分支新增）：0=现有方法（默认，既有预设/按书
    // 参数渲染结果不变）；1=OpenCV 均值法；2=OpenCV 高斯法。后两者的
    // 参数走 binBlock/binC（借鉴 OpenCV adaptiveThreshold 的算法口径：
    // replicate 补边、阈值 = 局部统计量 − C、src > T 时为白）。
    int binMethod = 0;       // 0/1/2
    int binBlock = 25;       // blockSize（奇数，3..99，内部强制奇数）
    int binC = 10;           // C（-50..50，可正可负）
    // 手动色调级（v1.6.1 分支新增）：色阶（每通道五参数）＋曲线（每
    // 通道点列）。串在自动级之后、锐化之前，顺序 色阶 -> 曲线。
    LevelsParams levels[4];
    std::vector<CurvePoint> curvePts[4];

    bool LevelsActive() const {
        for (const auto& lv : levels)
            if (!lv.IsIdentity()) return true;
        return false;
    }
    bool CurvesActive() const {
        for (const auto& cp : curvePts)
            if (!CurveIsIdentity(cp)) return true;
        return false;
    }
    int brightness = 0;      // -100..100
    int contrast = 0;        // -100..100
    int gamma100 = 100;      // γ×100，20..300
    bool split = false;      // 双页分割（结构性操作，不在 ApplyPipe 内，由调用方取半页）
    int splitOffset = 0;     // 中缝手动偏移，‰ of 宽（-100..100）
    bool forceAlpha = false; // 强制透明（纸白 -> alpha 0）

    bool BcgActive() const { return brightness != 0 || contrast != 0 || gamma100 != 100; }
    // 任一像素级处理开启（split 是结构开关，不计入）。
    bool AnyPixelOp() const {
        return illum || deskew || deskewManual100 != 0 || dewarp || crop || despeckle || sharpen ||
               clahe || descreen || ink || binarize || BcgActive() || forceAlpha ||
               LevelsActive() || CurvesActive();
    }
    bool operator==(const PipeParams& o) const;
    bool operator!=(const PipeParams& o) const { return !(*this == o); }
    // 稳定序列化：INI 存储与缓存签名共用。格式 v1;k=v;...（纯 ASCII）。
    std::string Signature() const;
    static bool Parse(const std::string& s, PipeParams& out);
};

// 内置预设（计划定版三档）。
PipeParams PipePresetPhoto(); // 拍照书：照度+纠斜+裁边+弱去噪+轻锐化
PipeParams PipePresetPrint(); // 影印书：纠斜+裁边+去噪+锐化
PipeParams PipePresetText();  // 文字书：纠斜+裁边+二值化+去噪

// ---------- 页面分析（在缩小图上算，坐标以分析图自身尺寸为准） ----------
// 分析与具体参数无关（测角/内容框/中缝都是页面固有量），按页缓存一次即可；
// ApplyPipe 按 img 与 ana 的尺寸比把坐标映射到目标图。
struct PageAnalysis {
    bool valid = false;
    int anaW = 0, anaH = 0;  // 分析图尺寸
    double skewDeg = 0.0;    // 内容倾角：正值 = 内容顺时针倾（直线自左向右下行）
    bool hasCrop = false;
    int cropX = 0, cropY = 0, cropW = 0, cropH = 0; // 内容框（已去黑边，分析图坐标）
    // 页域：剥边（黑带/阴影带）之后剩余的页面范围（分析图坐标）。裁边
    // 的边距外扩只许在页域内进行，否则边距会回吃黑带（v1.3.0 实测缺陷）。
    int pageX = 0, pageY = 0, pageW = 0, pageH = 0;
    int spineX = -1;         // 中缝 x（分析图坐标），-1 = 未检出
    // 曲面展平位移场（v1.4.0 实验）：由文字行基线曲线估得，仅纵向。
    // dwGrid 为 dwGridW×dwGridH 粗网格（覆盖整幅分析图），值 = 输出像素
    // 采样输入时要加的 y 位移（分析图坐标像素）；ApplyPipe 在纠斜之前
    // 应用（基线曲线已剥离线性倾斜分量，残余倾角仍归纠斜处理）。
    // hasDewarp=false 表示本页无可靠弯曲场（平页/图多字少/表格页），
    // 展平自动跳过。dwMaxAmp = 场内最大 |位移|（分析像素），作质量指标。
    bool hasDewarp = false;
    int dwGridW = 0, dwGridH = 0;
    std::vector<float> dwGrid;
    float dwMaxAmp = 0.0f;
};

// 在 img（建议最长边 ≤1400 的缩小图）上做全部检测。
PageAnalysis AnalyzePage(const PixImage& img);
// 单项检测（测试与分析共用），gray 为 w*h 灰度。
double DetectSkewDeg(const std::vector<uint8_t>& gray, int w, int h); // ±5° 投影法：粗扫 0.25°->细扫 0.05°->抛物线插值，精度 ≤0.1°
int DetectSpineX(const std::vector<uint8_t>& gray, int w, int h);      // 未检出返回 -1
bool DetectContentBox(const std::vector<uint8_t>& gray, int w, int h, int& x, int& y, int& cw,
                      int& ch);
// 同上，并带出页域（剥边后范围，图坐标）：rx/ry/rw/rh 任一为 nullptr 时不带出。
bool DetectContentBoxR(const std::vector<uint8_t>& gray, int w, int h, int& x, int& y, int& cw,
                       int& ch, int* rx, int* ry, int* rw, int* rh);
// 曲面展平位移场估计（v1.4.0 实验）：在内容框 (bx,by,bw,bh) 内做连通域
// 字形串行 → 每行基线点阵 → 鲁棒三次多项式拟合曲线减去鲁棒直线拟合
// （曲率分量），再叠加宽窗平滑残差的二级修正；行间纵向插值成 64×85
// 位移场。成功（≥3 条有效弯曲线）返回 true 并填 grid/gw/gh/maxAmp；
// 平页、图多字少、表格页等无可靠文字行时返回 false（调用方跳过展平）。
bool DetectDewarpField(const std::vector<uint8_t>& gray, int w, int h, int bx, int by, int bw,
                       int bh, std::vector<float>& grid, int& gw, int& gh, float& maxAmp);

// ---------- 单项操作（原地作用于 PixImage 副本） ----------
void ToGray(const PixImage& img, std::vector<uint8_t>& gray);
// 曲面展平应用：按 ana 的位移场（分析图坐标）对 img 做纵向重映射
// （双线性，位移按 img/ana 的纵向尺寸比缩放，再乘 strengthPct%）。
// ana 无场（hasDewarp=false）或强度 0 时不动。
void DewarpImage(PixImage& img, const PageAnalysis& ana, int strengthPct);
// 内容顺时针旋转 cwDeg 度（双线性，白底填充，画布尺寸不变）。
void RotateImageCW(PixImage& img, double cwDeg);
void IllumCorrect(PixImage& img, int strengthPct); // 背景光照面估计后相除
void ApplyBcg(PixImage& img, int brightness, int contrast, int gamma100); // LUT
void Despeckle(PixImage& img, int maxArea);        // 抹除 ≤maxArea 的暗色连通域
void SharpenUsm(PixImage& img, int amountPct, int radius); // 亮度 USM（旧实现，保留作对照/测试基准）
// 引导滤波多尺度细节锐化（v1.1.0 替换管线内的 USM）：亮度拆基础层＋细节层
// （自引导滤波，O(N) 与半径无关），细节分细/中两带（中带增益 > 细带），
// 细节先做软阈值去噪（coring），输出钳制到局部 min/max —— 无光晕、无噪点放大。
void SharpenGuided(PixImage& img, int amountPct, int radius);
void ApplyClahe(PixImage& img, double clipLimit); // CLAHE（仅亮度，clip 1.5..2.5，内部按 75% 与原图混合）
// 墨色加深（v1.3.0 新增一级）：估计文字墨芯电平（亮度低分位）与纸面电平
// （高分位），用带软拐点的双边曲线把暗端墨芯拉向 ~34、亮端纸面推向
// 255（顺带压透印）；中段基本不动、只作用于亮度（RGB 等量增减，不动
// 色度）。淡印/铅笔字位于中段下沿、软拐点外，基本保留。
void InkDeepen(PixImage& img, int strengthPct);
// 同上，但墨芯/纸面电平只在未保护区（掩膜 <128）估计：整页直方图的
// 低分位会被大面积暗照片劫持（照片像素比文字更暗），估计须避开图像区。
void InkDeepen(PixImage& img, int strengthPct, const std::vector<uint8_t>* protectMask);
// 二值/近二值图的边缘去毛刺（v1.3.0，与连通域去噪点同属清理级）：
// 贴直边的 1px 凸点（黑邻居恰成一侧整排）与拐角型凸刺置白、单像素
// 缺口（白像素黑邻居 ≥7）置黑；内部先验二值性（中间灰带像素 >2%
// 时整体跳过）。判据刻意保守：1px 直线（含端点）、≥2px 笔画、3×3
// 以上点状笔画（标点）都不受影响，孤点清除归连通域去噪点管。
void DeburrBinary(PixImage& img);
// 图像区保护掩膜（v1.3.0）：块级统计找「大面积连续暗区」（照片/超声
// 等图像内容），输出与 img 同尺寸的 uint8 掩膜（0=不保护，255=全保
// 护，边缘羽化）。ApplyPipe 用它豁免/减弱照度、CLAHE、墨色加深与锐化
// 在图像区的作用，防止黑底被平场提灰、斑点噪声被锐化放大。
void ComputeImageProtectMask(const PixImage& img, std::vector<uint8_t>& mask);
void Descreen(PixImage& img); // 去网纹：三通道强平滑（近似高斯 σ≈2），压掉网屏点阵频率
void BinarizeAdaptive(PixImage& img, int window, int offset); // 局部均值阈值（现有方法：方窗截断边界）
// OpenCV adaptiveThreshold 口径的两种借鉴实现（v1.6.1 分支新增，算法
// 借鉴、零依赖）：replicate 补边凑满 blockSize 方窗；T = 局部统计量 − C；
// gray > T -> 255，否则 0（严格大于，与 OpenCV THRESH_BINARY 一致）。
// 均值法 = 方窗算术均值（四舍五入到整数电平后比较）；高斯法 = 可分离
// 高斯加权和（σ 按 OpenCV getGaussianKernel 的 blockSize 推导公式）。
void BinarizeCvMean(PixImage& img, int blockSize, int c);
void BinarizeCvGauss(PixImage& img, int blockSize, int c);
// 手动色调级（v1.6.1 分支新增）：色阶 LUT 按 Photoshop 语义
// （t=clamp((i−inB)/(inW−inB)); t^（1/γ); out=outB+t*(outW−outB)）；
// 曲线 LUT 由控制点经 Fritsch–Carlson 单调三次插值生成（单调段保单
// 调、无过冲回环）。恒等参数时 LUT 逐项恒等。
void BuildLevelsLut(const LevelsParams& lv, uint8_t lut[256]);
void BuildCurveLut(const std::vector<CurvePoint>& pts, uint8_t lut[256]);
// 应用口径：R/G/B 通道各走本通道 LUT；亮度通道走「等量增减」增量法
// （与 InkDeepen 同口径，不动色度）。RGB 通道先行、亮度增量在其结果
// 上计算。多通道同时非恒等时按此序叠加。
void ApplyLevels(PixImage& img, const LevelsParams levels[4]);
void ApplyCurves(PixImage& img, const std::vector<CurvePoint> curves[4]);
void ForceAlpha(PixImage& img); // 纸白->0、墨->255（直线 alpha，未预乘）
void CropInPlace(PixImage& img, int x, int y, int w, int h);
// 等比缩小（盒采样均值），最长边降到 maxDim 以内；已更小则原样返回。
PixImage DownscaleTo(const PixImage& img, int maxDim);
// 取半页：spineX 为全图坐标中缝，left=true 取左半（含中缝列），否则右半。
PixImage SplitHalf(const PixImage& img, int spineX, bool left);

// 管线裁边框（ApplyPipe 裁边步的单一出处）：按分析内容框 + 边距 + 页域
// 钳制算出裁边实际作用的框（imgW/imgH 坐标系）。未启用裁边或分析无效
// 时返回 false。OCR 坐标换算（ocr.h 的 OcrCoordXform）靠它取裁边偏移，
// 与管线本体共用同一计算，避免两处口径漂移。
bool ComputePipeCropRect(int imgW, int imgH, const PipeParams& p, const PageAnalysis* ana,
                         int& x, int& y, int& w, int& h);

// 全管线（不含 split）：曲面展平 -> deskew -> 照度 -> 裁边 -> 去网纹 -> BCG -> CLAHE（非二值化时）
// -> 墨色加深（非二值化时）-> 色阶 -> 曲线（手动色调级，全强度、不回混；恒等时跳过）
// -> (二值化->去噪->去毛刺 | 去噪->引导锐化) -> 透明。
// 展平排在纠斜之前：位移场在原始分析坐标里估得，先展平再转残余倾角。
// 照度/CLAHE/墨色/锐化在图像区（保护掩膜）内被豁免或减弱。
// ana 可为 nullptr（跳过依赖分析的纠斜测角与裁边；手动微调角仍生效）。
void ApplyPipe(PixImage& img, const PipeParams& p, const PageAnalysis* ana);
