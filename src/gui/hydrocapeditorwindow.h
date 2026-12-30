#pragma once

#include <QDialog>
#include <QList>
#include <QString>

#include <memory>

namespace hydrocap::gui {

class HydrocapEditorWindow final : public QDialog {
    Q_OBJECT
public:
    explicit HydrocapEditorWindow(QWidget* parent = nullptr);
    ~HydrocapEditorWindow() override;
    void openRecording(const QString& path, const QString& directory);

    /** @brief 撤销上一次剪辑操作。 */
    bool undo();
    /** @brief 重做已撤销的剪辑操作。 */
    bool redo();
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;

    /** @brief 将当前剪辑工程保存为 `.hcap.json` 文件。 */
    bool saveProjectToFile(const QString& filePath, QString* error = nullptr);
    /** @brief 从 `.hcap.json` 文件加载剪辑工程。 */
    bool openProjectFromFile(const QString& filePath, QString* error = nullptr);
    /** @brief 打开字幕与配音对话框（复用 HydrocapSubtitleDialog）。 */
    void openSubtitleDialog();

protected:
    void resizeEvent(QResizeEvent* event) override;
    void done(int result) override;

private:
    struct Workspace;
    std::unique_ptr<Workspace> m_workspace;
};

} // namespace hydrocap::gui
