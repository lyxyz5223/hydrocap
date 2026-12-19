#pragma once

#include <QDialog>
#include <QList>
#include <QString>

#include <memory>

namespace wpsrec::gui {

class WpsRecEditorWindow final : public QDialog {
    Q_OBJECT
public:
    explicit WpsRecEditorWindow(QWidget* parent = nullptr);
    ~WpsRecEditorWindow() override;
    void openRecording(const QString& path, const QString& directory);

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    struct Workspace;
    std::unique_ptr<Workspace> m_workspace;
};

} // namespace wpsrec::gui
