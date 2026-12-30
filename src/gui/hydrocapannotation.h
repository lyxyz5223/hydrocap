#pragma once

/**
 * @file hydrocapannotation.h
 * @brief 录制中的画笔标注：透明覆盖层负责取鼠标，视频处理器负责把笔画烧进画面。
 * @note 为什么是"覆盖层 + 处理器"两件东西：覆盖层如果用 `WDA_EXCLUDEFROMCAPTURE`
 *       排除出捕获（和悬浮条一样），屏幕录制就拍不到它；窗口录制更是根本拍不到别的窗口。
 *       所以笔画必须由处理器在最终帧上重新画一遍，覆盖层只负责交互与预览。
 *       两边的笔画都用**归一化坐标**保存：区域/窗口大小一变，处理器按最终帧尺寸换算，
 *       笔画始终落在同一个相对位置，不会被拉伸。
 */

#include "hydrocap/port/ihydrocapmediaprocessor.h"

#include <QColor>
#include <QImage>
#include <QObject>
#include <QPointF>
#include <QRegion>
#include <QString>
#include <QStringList>
#include <QTransform>
#include <QVector>
#include <QWidget>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <functional>
#include <vector>

class QButtonGroup;
class QLabel;
class QInputDialog;
class QCloseEvent;
class QToolButton;
class QPainter;
class QResizeEvent;
class QSpinBox;

namespace hydrocap::gui {

enum class HydrocapImageFit { Stretch, Contain, Cover };

struct HydrocapSourceAppearance {
    qreal opacity{1.0};
    QRectF crop{0, 0, 1, 1};
    HydrocapImageFit fit{HydrocapImageFit::Stretch};
    qreal frameAspect{0};
    int fontPixels{48};
    Qt::Alignment alignment{Qt::AlignLeft};
    qreal lineHeight{1.0};
    QColor backgroundColor{20, 20, 20, 180};
    bool operator==(const HydrocapSourceAppearance&) const = default;
};

struct HydrocapSourceLayerVisual {
    QImage image;
    std::optional<QPointF> position;
    qreal scale{1.0};
    qreal rotation{0.0};
    bool visible{true};
    bool sharedCapture{false};
    // 文字图层：image 只作为 48px 基准布局用的度量图；真正绘制时按目标尺寸重新渲染文字，
    // 避免放大位图导致发虚。
    QString text;
    QString fontFamily;
    QColor textColor{Qt::white};
    bool bold{false};
    bool textBackground{true};
    std::optional<QRectF> canvasPlacement;
    HydrocapSourceAppearance appearance;
};

QImage renderSourceTextImage(const QString& text, const QString& family, const QColor& color,
                             bool bold, bool background, int fontPixels = 48, qreal lineHeight = 1);
struct HydrocapImagePlacement {
    QRectF destination;
    QRectF source;
};
HydrocapImagePlacement sourceImagePlacement(const QRectF& bounds, const QSize& size,
                                            const HydrocapSourceAppearance& appearance);
void paintSourceImage(QPainter& painter, const QRectF& bounds, const QImage& image,
                      const HydrocapSourceAppearance& appearance);
std::vector<QRect> sourceLayerRects(const QSize& size,
                                    const QList<HydrocapSourceLayerVisual>& layers);
QTransform sourceLayerTransform(const QRectF& bounds, qreal rotation);
struct HydrocapLayerFootprint {
    QRect extent;
    QRegion opaque;
    bool known{true};
};
HydrocapLayerFootprint sourceLayerFootprint(const HydrocapSourceLayerVisual& layer, const QRectF& bounds,
                                          const QSize& inputSize = {});
QList<bool> visibleCompositionLayers(const QRect& canvas, const QList<HydrocapLayerFootprint>& layers,
                                    QList<QRegion>* opaqueAbove = nullptr);
void paintSourceLayer(QPainter& painter, const QRectF& bounds,
                      const HydrocapSourceLayerVisual& layer);
void paintSourceLayers(QPainter& painter, const QRect& canvas,
                       const QList<HydrocapSourceLayerVisual>& layers, bool clipToCanvas = true);
std::shared_ptr<port::IHydrocapVideoProcessor> makeSourceLayers(QList<HydrocapSourceLayerVisual> layers,
                                                             bool opaqueBackground = false,
                                                             std::shared_ptr<const QList<bool>> visibility = {});
std::shared_ptr<port::IHydrocapVideoProcessor> makeLiveScreenLayer(
    HydrocapSourceLayerVisual layer, std::function<QImage()> latest);
std::shared_ptr<port::IHydrocapVideoProcessor> makeScreenPlacement(const QRectF& placement);
std::shared_ptr<port::IHydrocapVideoProcessor> makeSharedScreenLayers(
    const QRectF& primary, QList<HydrocapSourceLayerVisual> layers);

/**
 * @brief 原始屏幕帧的共享快照。
 * @note 处理器链开头把采集器送来的屏幕帧存下来，之后每个屏幕来源按自己在列表中
 *       的位置把这一帧画回画布，屏幕不再是只能垫在最底下的特例。
 */
class HydrocapScreenSnapshot final {
public:
    /** @brief 记录当前帧（只保留引用，帧本身不可变）。 */
    void store(const media::HydrocapVideoFrame& frame);
    /** @brief 取最近记录的帧；没有记录过时返回空。 */
    [[nodiscard]] std::optional<media::HydrocapVideoFrame> frame() const;

private:
    mutable std::mutex m_mutex;
    std::optional<media::HydrocapVideoFrame> m_frame;
};

/** @brief 记录输入帧的屏幕快照处理器，原样放行输入帧。 */
std::shared_ptr<port::IHydrocapVideoProcessor> makeScreenSnapshot(
    std::shared_ptr<HydrocapScreenSnapshot> snapshot);
/** @brief 把快照里的屏幕帧按归一化矩形画到当前画布上（屏幕采集基项）。 */
std::shared_ptr<port::IHydrocapVideoProcessor> makeScreenBlit(
    std::shared_ptr<HydrocapScreenSnapshot> snapshot, const QRectF& placement);
/** @brief 把快照里的屏幕帧按图层矩形画到当前画布上（屏幕副本图层）。 */
std::shared_ptr<port::IHydrocapVideoProcessor> makeScreenLayerBlit(
    std::shared_ptr<HydrocapScreenSnapshot> snapshot, const HydrocapSourceLayerVisual& layer);

/** @brief 标注工具。 */
enum class HydrocapAnnotationTool : int {
    Pen = 0,     /**< 细线画笔。 */
    Highlighter, /**< 半透明粗高亮。 */
    Rectangle,   /**< 空心矩形。 */
    Arrow,       /**< 箭头。 */
    Eraser,      /**< 擦除（按笔画整条删除）。 */
    Number,
    Text,
};

constexpr bool isAnnotationLabel(HydrocapAnnotationTool tool)
{
    return tool == HydrocapAnnotationTool::Number || tool == HydrocapAnnotationTool::Text;
}

/** @brief 一笔标注，坐标全部归一化到 0..1。 */
struct HydrocapAnnotationStroke {
    HydrocapAnnotationTool tool{HydrocapAnnotationTool::Pen};
    QColor color{255, 82, 82};
    double widthRatio{0.004}; /**< 线宽 / min(宽,高)，保证窗口缩放时比例不变。 */
    QVector<QPointF> points;  /**< 矩形用两对角点或四个顶点，箭头用首尾两点。 */
    QSize samplingSize;      /**< 落笔时的画布物理像素尺寸，用于确定降噪容差。 */
    double samplingScale{1.0}; /**< 旧存档中已经写入采样点的缩放倍率。 */
    QTransform placement{}; /**< 自由笔画在原始采样坐标之外应用的编辑变换。 */
    QString text{};
    int number{0};
};

QVector<QPointF> annotationRectangleCorners(const HydrocapAnnotationStroke& stroke);
QStringList encodeDrawing(const std::vector<HydrocapAnnotationStroke>& strokes);
std::vector<HydrocapAnnotationStroke> decodeDrawing(const QStringList& records);
void transformAnnotationStroke(HydrocapAnnotationStroke& stroke, const QTransform& transform,
                               double scale = 1.0, bool rotate = false);

/**
 * @brief 标注绘制器：把笔画画到任意尺寸的透明图上。
 * @param[in,out] painter 已经按目标尺寸设置好的画笔。
 * @param[in]     size    目标画布在 painter 坐标系中的尺寸。
 * @param[in]     strokes 归一化笔画。
 * @note 覆盖层与视频处理器共用它，预览与成片才不会"看起来不一样"。
 */
void paintAnnotationStrokes(QPainter& painter, const QSize& size,
                            const std::vector<HydrocapAnnotationStroke>& strokes,
                            bool inProgress = false);

QImage makeAnnotationImage(const QSize& logicalSize, qreal pixelRatio);
bool annotationImageMatches(const QImage& image, const QSize& logicalSize, qreal pixelRatio);

/**
 * @brief 计算笔画在给定画面尺寸下的脏矩形（像素，已含线宽与抗锯齿余量）。
 * @return 空矩形表示没有可画的笔画。
 */
[[nodiscard]] QRect annotationDirtyRect(const std::vector<HydrocapAnnotationStroke>& strokes,
                                        const QSize& size, bool clipToCanvas = true);

/**
 * @brief 透明标注覆盖层。
 * @note 同时是 `IHydrocapVideoProcessor`：`process()` 在采集/编码线程上调用，
 *       因此笔画读写都过一把锁；覆盖层只改 `m_strokes`，不碰帧。
 */
class HydrocapAnnotationOverlay final : public QWidget, public port::IHydrocapVideoProcessor {
    Q_OBJECT

public:
    explicit HydrocapAnnotationOverlay(QWidget* parent = nullptr);
    ~HydrocapAnnotationOverlay() override;

    /** @brief 开始一轮标注：进入可画状态（不清笔画，隐藏再打开能接着画）。 */
    void begin();

    /** @brief 清空笔画并退出可画状态；每次开始新录制时调用。 */
    void reset();

    /** @brief 结束一轮标注：退画状态，但保留笔画直到下一轮 begin()。 */
    void end();

    /** @brief 是否处于可画状态（不影响 `process()` 的开关）。 */
    [[nodiscard]] bool active() const noexcept { return m_active; }

    /** @brief 打开/关闭成片合成；关闭时哪怕还有笔画也原样放行。 */
    void setCompositing(bool enabled);

    [[nodiscard]] bool compositing() const noexcept { return m_compositing; }

    void setTool(HydrocapAnnotationTool tool);
    [[nodiscard]] HydrocapAnnotationTool tool() const noexcept { return m_tool; }

    void setColor(const QColor& color);
    [[nodiscard]] QColor color() const noexcept { return m_color; }

    void setWidthPixels(int pixels);
    [[nodiscard]] int widthPixels() const noexcept { return m_widthPixels; }

    void undo();
    void clear();

    /** @brief 用归一化点擦除命中的笔画；返回是否真的删掉了东西。 */
    bool eraseAt(const QPointF& normalized, double radiusRatio);

    [[nodiscard]] std::size_t strokeCount() const;
    [[nodiscard]] bool hasStrokes() const;
    [[nodiscard]] std::vector<HydrocapAnnotationStroke> snapshot() const;
    void replaceStrokes(std::vector<HydrocapAnnotationStroke> strokes);

    // 嵌入式编辑器可以保留自己的选区交互，使用画布局部坐标交给同一个绘图组件。
    void startStroke(const QPointF& position);
    void extendStroke(const QPointF& position);
    void finishStroke(const QPointF& position);
    void paintDrawing(QPainter& painter);

    /** @brief 是否有过改动（用于主窗口判断是否需要保留覆盖层）。 */
    [[nodiscard]] bool dirty() const noexcept { return m_dirty; }

    // IHydrocapVideoProcessor
    [[nodiscard]] std::string_view name() const noexcept override { return "annotation"; }
    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override;
    [[nodiscard]] media::HydrocapVideoFormat outputFormat(
        const media::HydrocapVideoFormat& in) const override
    {
        return in;
    }

signals:
    /** @brief 用户按 Esc 或工具栏关闭按钮要求退出标注。 */
    void closeRequested();
    /** @brief 笔画数变化，供工具栏更新撤销/清空按钮。 */
    void strokesChanged();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    void excludeFromCapture();
    void startLabel(HydrocapAnnotationStroke stroke);
    void commitLabel(HydrocapAnnotationStroke stroke);
    [[nodiscard]] QPointF normalized(const QPointF& local) const;
    void ensureCache();
    void rebuildCache();
    void paintCurrentIntoCache();
    void invalidateCache();

    mutable std::mutex m_mutex;
    std::vector<HydrocapAnnotationStroke> m_strokes;
    HydrocapAnnotationStroke m_current;
    QImage m_cache;
    QImage m_compositeScratch; /**< 处理器复用的整帧叠加图，避免每帧分配几十 MB。 */
    /**
     * @brief 已提交笔画渲染出的叠加图缓存。
     *
     * 录制时每帧都重画整条笔迹代价很高（4K 下尤其明显），而笔迹只在鼠标松开、
     * 撤销、清空时变化。这里按 `m_strokesRevision` 缓存叠加图和它覆盖的非空分块，
     * 每帧只做像素混合，不再跑 QPainter。
     */
    QRect m_overlayDirty;
    std::vector<QRect> m_overlayRects;
    quint64 m_strokesRevision{0};
    quint64 m_overlayRevision{0};
    bool m_overlayValid{false};
    std::vector<std::shared_ptr<media::HydrocapFrameBuffer>> m_frameScratch; /**< 输出帧缓冲复用池。 */
    /**
     * @brief 串行化合成与缓冲释放。
     * @note 合成缓冲和输出帧复用池是 process() 与 end()/reset() 共享的；只在 m_mutex
     *       里读笔画、随后释放锁去合成，会让 end() 在合成中途清掉这些缓冲，直接崩溃。
     *       这把锁只覆盖合成本身，不覆盖下游 onVideoFrame。
     */
    std::mutex m_renderMutex;
    bool m_cacheValid{false};
    bool m_drawing{false};
    bool m_active{false};
    std::atomic<bool> m_compositing{false};
    bool m_dirty{false};
    HydrocapAnnotationTool m_tool{HydrocapAnnotationTool::Pen};
    QColor m_color{255, 82, 82};
    int m_widthPixels{4};
    QInputDialog* m_textDialog{nullptr};
};

/**
 * @brief 标注工具栏：工具、颜色、粗细、撤销、清空、退出。
 * @note 预览工具窗口由主窗口持有，可在桌面上拖动。录制时绘制工具、录制工具、标注画布为独立窗口，层次为
 *       “录制工具 > 绘制工具 > 标注画布”，由主窗口 raiseOverlayStack() 维护；
 *       不要把它挂成画布子控件，否则拖动会卡。
 */
class HydrocapAnnotationToolbar final : public QWidget {
    Q_OBJECT

public:
    enum class Mode { Default, PreviewWindow };
    explicit HydrocapAnnotationToolbar(QWidget* parent = nullptr, Mode mode = Mode::Default);

    void bindCanvas(HydrocapAnnotationOverlay& canvas);

    void setTool(HydrocapAnnotationTool tool);
    void setColor(const QColor& color);
    void setWidthPixels(int pixels);
    void setCanUndo(bool canUndo);
    void setCanClear(bool canClear);

signals:
    void toolChanged(HydrocapAnnotationTool tool);
    void colorChanged(const QColor& color);
    void widthChanged(int pixels);
    void undoRequested();
    void clearRequested();
    void closeRequested();

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    void excludeFromCapture();
    void pickColor();

    bool m_excludeFromCapture{true};
    QLabel* m_grip{nullptr};
    bool m_dragging{false};
    QPoint m_dragOffset;
    QButtonGroup* m_toolButtons{nullptr};
    QToolButton* m_colorButton{nullptr};
    QToolButton* m_undoButton{nullptr};
    QToolButton* m_clearButton{nullptr};
    QToolButton* m_closeButton{nullptr};
    ::QSpinBox* m_widthSpin{nullptr};
    QColor m_color{255, 82, 82};
};

} // namespace hydrocap::gui
