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
    [[nodiscard]] bool saveProjectToFile(const QString& filePath, QString* error = nullptr);
    [[nodiscard]] bool openProjectFromFile(const QString& filePath, QString* error = nullptr);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void done(int result) override;

private:
    struct Workspace;
    std::unique_ptr<Workspace> m_workspace;
};

} // namespace hydrocap::gui
