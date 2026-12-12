#include "engine.hpp"
#include "main_window.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QString>

namespace {

std::string resolve_data_dir() {
    const QDir app_dir(QCoreApplication::applicationDirPath());
#if defined(__APPLE__)
    const QString bundle_data = QDir::cleanPath(app_dir.filePath(QStringLiteral("../Resources/data")));
    if (QDir(bundle_data).exists()) {
        return bundle_data.toStdString();
    }
#endif
    return app_dir.filePath(QStringLiteral("data")).toStdString();
}

} // namespace

int main(int argc, char* argv[]) {
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QCoreApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
#endif

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("MED9.1 Flasher"));
    app.setStyle(QStringLiteral("Fusion"));

    med9::EngineConfig cfg;
    cfg.data_dir = resolve_data_dir();

    med9::Engine engine(std::move(cfg));
    med9::ui::MainWindow window(engine);
    window.clamp_to_work_area();
    window.show();

    return app.exec();
}
