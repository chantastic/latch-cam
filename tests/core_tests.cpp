// What the engine promises, checked without a display: sync, crash-safe files, and a library that matches the disk.
#include "controller.h"
#include "drift.h"
#include "library.h"
#include "mcp.h"
#include "recorder.h"
#include "sceneedit.h"
#include "wavwriter.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#include <cmath>
#include <random>

class CoreTests : public QObject {
    Q_OBJECT

private:
    // Runs a simulated sound card that is `ppm` off the recorder's clock, delivering 10 ms chunks that arrive up to
    // `jitterMs` late, and returns how far the corrected audio is from where it should be, in samples.
    static double driftError(double ppm, double jitterMs, double seconds, double *measuredPpm)
    {
        const double deviceRate = 48000.0 * (1.0 + ppm * 1e-6);
        const double tone = 997.0;
        DriftCorrector corr(1);
        std::mt19937 rng(7);
        std::uniform_real_distribution<double> late(0.0, jitterMs / 1000.0);
        const int chunk = 480;
        std::vector<float> in(chunk), out;
        const double origin = seconds - 20.0; // judge the last 20 s, once the rate has been measured
        bool started = false;
        double worst = 0;
        qint64 produced = 0;
        for (qint64 n = 0; double(n) / deviceRate < seconds; n += chunk) {
            for (int i = 0; i < chunk; ++i)
                in[size_t(i)] = float(std::sin(2 * M_PI * tone * double(n + i) / deviceRate)); // the sound at that real instant
            const double captured = double(n + chunk) / deviceRate;
            if (!started && captured > origin - 1.0) {
                corr.setOrigin(origin);
                started = true;
            }
            corr.push(in.data(), chunk, captured + late(rng));
            out.clear();
            const int made = corr.pull(out);
            for (int i = 0; i < made; ++i) {
                const double t = origin + double(produced + i) / 48000.0;
                // Compare phases: an offset of one sample at 997 Hz is 0.13 rad.
                const double want = std::sin(2 * M_PI * tone * t);
                const double slope = 2 * M_PI * tone / 48000.0; // amplitude change per sample of offset, at most
                if (produced + i > 48000) // let the read position settle for a second
                    worst = std::max(worst, std::abs(double(out[size_t(i)]) - want) / slope);
            }
            produced += made;
        }
        if (measuredPpm)
            *measuredPpm = corr.ppm();
        return worst;
    }

private slots:
    void driftIsCorrected_data()
    {
        QTest::addColumn<double>("ppm");
        QTest::newRow("slow card, like a Volt 1") << -68.0;
        QTest::newRow("fast card") << 120.0;
        QTest::newRow("perfect card") << 0.0;
    }
    void driftIsCorrected()
    {
        QFETCH(double, ppm);
        double measured = 0;
        // Arrivals up to 3 ms late; five simulated minutes.
        const double worst = driftError(ppm, 3.0, 300.0, &measured);
        QVERIFY2(std::abs(measured - ppm) < 3.0, qPrintable(QStringLiteral("measured %1 ppm, device is %2").arg(measured).arg(ppm)));
        // Uncorrected, -68 ppm is 980 samples out after five minutes. Corrected, it stays within a few.
        QVERIFY2(worst < 8.0, qPrintable(QStringLiteral("corrected audio is up to %1 samples out").arg(worst)));
    }

    void wavIsPlayableAtEveryMoment()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("MIC.wav");
        WavWriter w;
        QString why;
        QVERIFY2(w.open(path, 2, 48000, 48000ull * 3600, "MIC", &why), qPrintable(why));
        std::vector<float> second(48000 * 2, 0.25f);
        w.write(second.data(), 48000);
        w.write(second.data(), 48000);
        w.write(second.data(), 24000); // half a second since the header was last rewritten
        // As a crash would leave it: no close(). The header already says two seconds.
        QFile raw(path);
        QVERIFY(raw.open(QIODevice::ReadOnly));
        const QByteArray head = raw.read(700);
        QCOMPARE(head.left(4), QByteArray("RIFF"));
        const int data = head.indexOf("data");
        QVERIFY(data > 0);
        QCOMPARE(qFromLittleEndian<quint32>(head.constData() + data + 4), quint32(2 * 48000 * 2 * 3));
        QVERIFY(head.contains("bext"));
        raw.close();
        // Recovery finds the half second after it.
        QCOMPARE(WavWriter::repair(path, &why), qint64(120000));
        w.close();
    }

    void projectsAndTakes()
    {
        QTemporaryDir home;
        qputenv("LATCH_HOME", home.path().toUtf8());
        Library lib;
        QString why;
        QVERIFY2(lib.open(&why), qPrintable(why));
        QVERIFY(!lib.currentProject().valid());
        QVERIFY(!lib.createProject("../escape", QString(), &why).valid());
        QVERIFY(!lib.createProject(".hidden", QString(), &why).valid());
        Project course = lib.createProject("Course Intro", QString(), &why);
        QVERIFY2(course.valid(), qPrintable(why));
        QVERIFY(QFile::exists(course.folder + "/project.json"));
        QVERIFY(!lib.createProject("course intro", QString(), &why).valid()); // names differ by more than case
        Project other = lib.createProject("Outro", QString(), &why);
        lib.useProject(course);
        QCOMPARE(lib.currentProject().name, QString("Course Intro"));
        QCOMPARE(lib.findProject("cour", &why).id, course.id);
        QCOMPARE(lib.findProject("tro", &why).valid(), false); // matches both

        const QJsonObject manifest{{"version", 1}, {"status", "complete"}, {"durationSeconds", 12.5}, {"files", QJsonArray()}, {"problems", QJsonArray()}};
        Take one = lib.createTake(course, QDateTime::currentDateTime(), manifest, &why);
        Take two = lib.createTake(course, QDateTime::currentDateTime(), manifest, &why);
        QVERIFY2(two.valid(), qPrintable(why));
        QCOMPARE(two.number, 2);
        QVERIFY(lib.refreshTake(one));
        QCOMPARE(one.duration, 12.5);
        QVERIFY(lib.rateTake(one, "good", "use this intro", true));
        QCOMPARE(lib.takes(course.id, "good").size(), 1);
        QCOMPARE(lib.takes(course.id, "unrated").size(), 1);
        QCOMPARE(one.manifest().value("note").toString(), QString("use this intro"));

        // The folders are the truth: a take copied in by hand appears after a rescan, with its transcript searchable.
        const QString copied = course.folder + "/takes/007 2026-01-01 10.00.00";
        QVERIFY(QDir().mkpath(copied));
        QJsonObject m = manifest;
        m.insert("number", 7);
        QVERIFY(writeJsonFile(copied + "/take.json", m));
        QFile text(copied + "/transcript.txt");
        QVERIFY(text.open(QIODevice::WriteOnly));
        text.write("Today we look at grid template areas, and screen capture.");
        text.close();
        QVERIFY(QDir().mkpath(course.folder + "/takes/not a take"));
        const QStringList skipped = lib.rescan(course);
        QCOMPARE(skipped.size(), 1);
        QCOMPARE(lib.takes(course.id).size(), 3);
        why.clear();
        QCOMPARE(lib.search("\"screen capture\"", 0, false, &why).size(), 1);
        QCOMPARE(lib.search("templat*", course.id, false, &why).size(), 1);
        QCOMPARE(lib.search("grid", other.id, false, &why).size(), 0);
        QCOMPARE(lib.search("it's (fine)?", 0, false, &why).size(), 0); // punctuation is harmless
        QVERIFY(why.isEmpty());

        // The next take never reuses a number that is on disk.
        QCOMPARE(lib.createTake(course, QDateTime::currentDateTime(), manifest, &why).number, 8);
    }

    void sceneOptions()
    {
        Scene scene;
        QString why;
        QVERIFY2(applySceneOptions(scene, {{"display", {"2"}}, {"system", {""}}, {"test-audio", {""}}}, &why), qPrintable(why));
        QCOMPARE(scene.outputs.size(), 4);
        QCOMPARE(scene.outputs[0].name, QString("SCREEN"));
        QCOMPARE(scene.outputs[1].name, QString("SCREEN 2"));
        QCOMPARE(scene.audioFor(scene.outputs[0]), QStringList({"SYSTEM", "TONE"}));

        QVERIFY(applySceneOptions(scene, {{"audio-in", {"SCREEN=system", "SCREEN 2="}}, {"area", {"SCREEN 2@1920x1080+100+200"}}, {"screen-fps", {"60"}}}, &why));
        QCOMPARE(scene.audioFor(scene.outputs[0]), QStringList({"SYSTEM"}));
        QVERIFY(scene.audioFor(scene.outputs[1]).isEmpty());
        QCOMPARE(scene.outputs[1].area, QRect(100, 200, 1920, 1080));
        QCOMPARE(scene.outputs[0].fps, 60);

        // A scene survives being saved.
        const Scene again = Scene::fromJson(QJsonDocument::fromJson(QJsonDocument(scene.toJson()).toJson()).object());
        QCOMPARE(again.outputs.size(), 4);
        QCOMPARE(again.outputs[1].area, QRect(100, 200, 1920, 1080));
        QVERIFY(again.audioFor(again.outputs[1]).isEmpty());

        QVERIFY(!applySceneOptions(scene, {{"screen-fps", {"24"}}}, &why));
        QVERIFY(!applySceneOptions(scene, {{"area", {"big"}}}, &why));
        QVERIFY(!applySceneOptions(scene, {{"audio-in", {"SCREEN=NOPE"}}}, &why));
        QVERIFY(!applySceneOptions(scene, {{"display", {"Studio Display"}}}, &why));
        QVERIFY(why.contains("desktop chooses"));
        QVERIFY(applySceneOptions(scene, {{"display", {"none"}}}, &why));
        QCOMPARE(scene.outputs.size(), 2);
    }

    // A whole take from generated sources: every file starts at the same instant and runs the same length.
    void takeIsInSync()
    {
        QTemporaryDir home;
        qputenv("LATCH_HOME", home.path().toUtf8());
        Library lib;
        QString why;
        QVERIFY(lib.open(&why));
        Project p = lib.createProject("Sync", QString(), &why);
        Scene scene;
        QVERIFY(applySceneOptions(scene, {{"test-video", {""}}, {"test-audio", {""}}}, &why));
        lib.saveScene(p, scene);

        Controller controller(&lib);
        QVERIFY2(controller.open(p, true, &why), qPrintable(why));
        QVERIFY2(controller.startTake(&why), qPrintable(why));
        QTest::qWait(1200);
        QVERIFY(controller.addMarker("here"));
        QTest::qWait(1300);
        const QJsonObject report = controller.stopTake();
        controller.close();
        QVERIFY2(report.value("problems").toArray().isEmpty(), QJsonDocument(report).toJson().constData());

        const double duration = report.value("durationSeconds").toDouble();
        QVERIFY(duration > 1.5);
        const Take take = lib.take(p.id, 1);
        QCOMPARE(take.status, QString("complete"));
        const QJsonObject manifest = take.manifest();
        QCOMPARE(manifest.value("markers").toArray().size(), 1);
        QVERIFY(manifest.value("startTimecode").toString().size() == 11);

        qint64 audioFrames = 0, videoFrames = 0;
        for (const QJsonValue &v : report.value("files").toArray()) {
            const QJsonObject f = v.toObject();
            QVERIFY2(QFileInfo(take.folder + "/" + f.value("name").toString()).size() > 1000, qPrintable(f.value("name").toString()));
            if (f.value("kind").toString() == "audio")
                audioFrames = qint64(f.value("frames").toDouble());
            else
                videoFrames = qint64(f.value("frames").toDouble());
        }
        // Sound is exact to the sample; picture to within a frame.
        QCOMPARE(audioFrames, qint64(std::llround(duration * 48000)));
        QVERIFY2(std::llabs(videoFrames - qint64(std::llround(duration * 30))) <= 1, qPrintable(QString::number(videoFrames)));

        // The movie really is a movie that starts at zero and carries the tone and a timecode.
        QProcess probe;
        probe.start("ffprobe", {"-v", "error", "-show_entries", "stream=codec_type,start_time:stream_tags=timecode", "-of", "json", take.folder + "/TEST.mov"});
        QVERIFY(probe.waitForFinished(20000));
        const QJsonArray streams = QJsonDocument::fromJson(probe.readAllStandardOutput()).object().value("streams").toArray();
        QVERIFY(streams.size() >= 3);
        bool sawVideo = false, sawAudio = false, sawTimecode = false;
        for (const QJsonValue &v : streams) {
            const QJsonObject s = v.toObject();
            sawVideo = sawVideo || s.value("codec_type").toString() == "video";
            sawAudio = sawAudio || s.value("codec_type").toString() == "audio";
            sawTimecode = sawTimecode || s.value("tags").toObject().value("timecode").toString() == manifest.value("startTimecode").toString();
            if (s.value("codec_type").toString() != "data")
                QCOMPARE(s.value("start_time").toString().toDouble(), 0.0);
        }
        QVERIFY(sawVideo && sawAudio && sawTimecode);
    }

    void agentsCanDriveIt()
    {
        QTemporaryDir home;
        qputenv("LATCH_HOME", home.path().toUtf8());
        Library lib;
        QString why;
        QVERIFY(lib.open(&why));
        McpServer server(&lib);
        auto call = [&](const QString &tool, const QJsonObject &args) {
            const QJsonObject reply = server.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"}, {"params", QJsonObject{{"name", tool}, {"arguments", args}}}});
            return reply.value("result").toObject();
        };
        const QJsonObject init = server.handle({{"jsonrpc", "2.0"}, {"id", 0}, {"method", "initialize"}, {"params", QJsonObject{{"protocolVersion", "2025-06-18"}}}});
        QCOMPARE(init.value("result").toObject().value("serverInfo").toObject().value("name").toString(), QString("latch-cam"));
        QVERIFY(server.handle({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}).isEmpty());
        QVERIFY(McpServer::tools().size() >= 18);

        QVERIFY(call("start_recording", {}).value("isError").toBool()); // no project yet
        QVERIFY(!call("create_project", {{"name", "Agent"}}).value("isError").toBool());
        QVERIFY(call("start_recording", {}).value("isError").toBool()); // nothing chosen
        QVERIFY(call("update_scene", {{"cameras", QJsonArray{"no such camera"}}}).value("isError").toBool());
        QVERIFY(call("update_scene", {{"nonsense", 1}}).value("isError").toBool());
        QVERIFY(call("trash_take", {{"take", 1}}).value("isError").toBool());
        QVERIFY(!call("list_takes", {}).value("isError").toBool());
        QVERIFY(!call("get_status", {}).value("isError").toBool());
    }
};

QTEST_GUILESS_MAIN(CoreTests)
#include "core_tests.moc"
