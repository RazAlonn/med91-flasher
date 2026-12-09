#include "engine.hpp"
#include "main_window.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QString>

int main(int argc, char* argv[]) {
    QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QCoreApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("MED9.1 Flasher"));
    app.setStyle(QStringLiteral("Fusion"));

    med9::EngineConfig cfg;
    cfg.data_dir =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("data")).toStdString();

    med9::Engine engine(std::move(cfg));
    med9::ui::MainWindow window(engine);
    window.clamp_to_work_area();
    window.show();

    return app.exec();
}
