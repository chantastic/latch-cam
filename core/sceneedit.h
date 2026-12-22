#pragma once
// Changes to a scene, as the `latch` command and agents ask for them: "--camera Logitech --mic none --system".
#include "library.h"

#include <QJsonObject>
#include <QMap>
#include <QStringList>

// Option name (without the dashes) to its values. A flag has one empty value.
using SceneOptions = QMap<QString, QStringList>;

struct SceneOptionSpec {
    const char *name;
    bool takesValue;
    const char *help;
};
const QList<SceneOptionSpec> &sceneOptionSpecs();

// Applies the options to the scene. Device names are matched against what is connected now.
bool applySceneOptions(Scene &scene, const SceneOptions &options, QString *error);
// The same from JSON, as agents send it: {"cameras": ["Logitech"], "system": true, "screen_fps": 60 …}.
bool sceneOptionsFromJson(const QJsonObject &args, SceneOptions *options, QString *error);
// A scene as people read it.
QJsonObject describeScene(const Scene &scene, const QString &projectFolder);
QString sceneText(const Scene &scene, const QString &projectFolder);
// "1920x1080+100+200", or "SCREEN 2@1920x1080+0+0".
bool parseArea(const QString &text, QString *output, QRect *area, QString *error);
