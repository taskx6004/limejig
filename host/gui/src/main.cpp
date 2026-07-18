#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScrollBar>
#include <QSizePolicy>
#include <QStyle>
#include <QSysInfo>
#include <QTabBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QTranslator>
#include <QVBoxLayout>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <exception>
#include <functional>
#include <limits>
#include <utility>

#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

constexpr int kProcedureCount = 11;
constexpr QEventLoop::ProcessEventsFlags kBusyWaitEventFlags = QEventLoop::AllEvents;
constexpr int kResultRecordSchemaVersion = 1;
constexpr int kResultRecordWriterVersion = 1;

struct AcceptancePolicyDocument {
    QJsonObject object;
    QByteArray bytes;
    QString path;
};

QJsonObject readJsonObject(const QString &path, QByteArray *bytes = nullptr)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QByteArray contents = file.readAll();
    const QJsonDocument document = QJsonDocument::fromJson(contents);
    if (!document.isObject()) {
        return {};
    }
    if (bytes != nullptr) {
        *bytes = contents;
    }
    return document.object();
}

bool syncCommittedFileAndParent(const QString &path)
{
#ifdef Q_OS_LINUX
    const QByteArray fileName = QFile::encodeName(path);
    const int fileDescriptor = ::open(fileName.constData(), O_RDONLY | O_CLOEXEC);
    if (fileDescriptor < 0) {
        return false;
    }
    const bool fileSynced = ::fsync(fileDescriptor) == 0;
    ::close(fileDescriptor);
    if (!fileSynced) {
        return false;
    }
    const QByteArray directory = QFile::encodeName(QFileInfo(path).absolutePath());
    const int descriptor = ::open(directory.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (descriptor < 0) {
        return false;
    }
    const bool synced = ::fsync(descriptor) == 0;
    ::close(descriptor);
    return synced;
#else
    Q_UNUSED(path);
    return true;
#endif
}

const AcceptancePolicyDocument &acceptancePolicyDocument()
{
    static const AcceptancePolicyDocument document = []() {
        QStringList candidates;
        const QString overridePath = QString::fromLocal8Bit(qgetenv("LIMEJIG_POLICY_PATH")).trimmed();
        if (!overridePath.isEmpty()) {
            candidates.append(overridePath);
        }
        candidates.append(QStringLiteral("/usr/share/limejig/policy/limesdr-mini-v2-test-policy.json"));
        candidates.append(QDir::current().filePath(QStringLiteral("policy/limesdr-mini-v2-test-policy.json")));
        candidates.append(QDir(QCoreApplication::applicationDirPath())
                              .filePath(QStringLiteral("../../../policy/limesdr-mini-v2-test-policy.json")));
        for (const QString &candidate : std::as_const(candidates)) {
            QByteArray bytes;
            const QJsonObject object = readJsonObject(candidate, &bytes);
            if (!object.isEmpty()) {
                return AcceptancePolicyDocument{object, bytes, QFileInfo(candidate).absoluteFilePath()};
            }
        }
        return AcceptancePolicyDocument{};
    }();
    return document;
}

QJsonObject policyRfWindow(int hardware, const QString &pathName)
{
    const QJsonObject policy = acceptancePolicyDocument().object;
    const QJsonObject hardwarePolicy =
        policy.value(QStringLiteral("hardware")).toObject()
            .value(QString::number(hardware)).toObject();
    return hardwarePolicy.value(QStringLiteral("rf_loopback")).toObject()
        .value(pathName).toObject();
}

bool numericWindow(const QJsonObject &window, double *minimum = nullptr,
                   double *maximum = nullptr)
{
    const QJsonValue minValue = window.value(QStringLiteral("min"));
    const QJsonValue maxValue = window.value(QStringLiteral("max"));
    if (!minValue.isDouble() || !maxValue.isDouble() ||
        minValue.toDouble() >= maxValue.toDouble()) {
        return false;
    }
    if (minimum != nullptr) {
        *minimum = minValue.toDouble();
    }
    if (maximum != nullptr) {
        *maximum = maxValue.toDouble();
    }
    return true;
}

QJsonObject policyReferenceObject()
{
    const AcceptancePolicyDocument &document = acceptancePolicyDocument();
    if (document.object.isEmpty() || document.bytes.isEmpty()) {
        return {};
    }
    QJsonObject reference;
    reference.insert(QStringLiteral("policy_id"),
                     document.object.value(QStringLiteral("policy_id")));
    reference.insert(QStringLiteral("policy_version"),
                     document.object.value(QStringLiteral("policy_version")));
    reference.insert(QStringLiteral("schema_version"),
                     document.object.value(QStringLiteral("schema_version")));
    reference.insert(
        QStringLiteral("sha256"),
        QString::fromLatin1(QCryptographicHash::hash(document.bytes, QCryptographicHash::Sha256).toHex()));
    reference.insert(QStringLiteral("filename"), QFileInfo(document.path).fileName());
    return reference;
}

QJsonObject buildProvenanceObject()
{
    const QJsonObject installed =
        readJsonObject(QStringLiteral("/usr/share/limejig/build-provenance.json"));
    if (!installed.isEmpty()) {
        return installed;
    }
    return QJsonObject{
        {QStringLiteral("source_commit"), QStringLiteral("source-tree")},
        {QStringLiteral("package_version"), QStringLiteral("source-tree")},
        {QStringLiteral("build_id"), QStringLiteral("source-tree")},
    };
}

void addResultRecordContract(QJsonObject &summary, const QString &toolName)
{
    summary.insert(QStringLiteral("record_schema"), QStringLiteral("limejig.result/v1"));
    summary.insert(QStringLiteral("record_schema_version"), kResultRecordSchemaVersion);
    summary.insert(QStringLiteral("record_complete"), true);
    summary.insert(QStringLiteral("created_at_utc"),
                   QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    summary.insert(
        QStringLiteral("tool"),
        QJsonObject{{QStringLiteral("name"), toolName},
                    {QStringLiteral("record_writer_version"), kResultRecordWriterVersion}});
    summary.insert(
        QStringLiteral("provenance"),
        QJsonObject{
            {QStringLiteral("policy"), policyReferenceObject()},
            {QStringLiteral("build"), buildProvenanceObject()},
            {QStringLiteral("host"),
             QJsonObject{{QStringLiteral("hostname"), QSysInfo::machineHostName()},
                         {QStringLiteral("machine"), QSysInfo::currentCpuArchitecture()},
                         {QStringLiteral("qt"), QString::fromLatin1(qVersion())}}},
        });
}

const char *const kProcedureNames[kProcedureCount] = {
    QT_TRANSLATE_NOOP("MainWindow", "Fixture interlock and 5V power gate"),
    QT_TRANSLATE_NOOP("MainWindow", "USB inventory"),
    QT_TRANSLATE_NOOP("MainWindow", "Classify DUT state"),
    QT_TRANSLATE_NOOP("MainWindow", "Recover FT601 and verify USB restart"),
    QT_TRANSLATE_NOOP("MainWindow", "Restore QSPI and activate gateware"),
    QT_TRANSLATE_NOOP("MainWindow", "Verify FT601 profile and serial"),
    QT_TRANSLATE_NOOP("MainWindow", "Verify active QSPI gateware"),
    QT_TRANSLATE_NOOP("MainWindow", "Initialize LimeSuiteNG"),
    QT_TRANSLATE_NOOP("MainWindow", "Run VCO range"),
    QT_TRANSLATE_NOOP("MainWindow", "Run onboard plateau"),
    QT_TRANSLATE_NOOP("MainWindow", "Run final batch acceptance"),
};

const char *const kDutLabels[] = {
    QT_TRANSLATE_NOOP("MainWindow", "Board State"),
    QT_TRANSLATE_NOOP("MainWindow", "Fixture State"),
    QT_TRANSLATE_NOOP("MainWindow", "FT601 USB"),
    QT_TRANSLATE_NOOP("MainWindow", "FT601 Config"),
    QT_TRANSLATE_NOOP("MainWindow", "Serial"),
    QT_TRANSLATE_NOOP("MainWindow", "QSPI / Gateware"),
    QT_TRANSLATE_NOOP("MainWindow", "Lime Device"),
    QT_TRANSLATE_NOOP("MainWindow", "FW/GW/HW"),
    QT_TRANSLATE_NOOP("MainWindow", "Board Temp"),
    QT_TRANSLATE_NOOP("MainWindow", "Last Result"),
    QT_TRANSLATE_NOOP("MainWindow", "DUT 5V"),
    QT_TRANSLATE_NOOP("MainWindow", "5V Current"),
};

struct CommandResult {
    int exitCode = 127;
    bool timeout = false;
    bool cancelled = false;
    QString stdoutText;
    QString stderrText;
};

struct DutImageInfo {
    QString firmware;
    QString gateware;
    QString gatewareRevision;
    QString hardware;
    QString temperatureC;

    bool hasAnyVersion() const
    {
        return !firmware.isEmpty() || !gateware.isEmpty() || !hardware.isEmpty();
    }

    QString gatewareText() const
    {
        if (gateware.isEmpty()) {
            return {};
        }
        if (gatewareRevision.isEmpty() || gateware.contains('.')) {
            return gateware;
        }
        return QStringLiteral("%1.%2").arg(gateware, gatewareRevision);
    }

    bool hasUsableGateware() const
    {
        const QString text = gatewareText();
        return !text.isEmpty() && text != QStringLiteral("0") && text != QStringLiteral("0.0");
    }
};

enum class Ft601UsbProfile {
    Absent,
    Stock,
    Lime,
    Unknown,
};

Ft601UsbProfile classifyFt601UsbProfile(const QString &inventory,
                                        const QString &descriptors = {})
{
    if (!inventory.contains(QStringLiteral("0403:601f"), Qt::CaseInsensitive)) {
        return Ft601UsbProfile::Absent;
    }

    const QString combined = inventory + QLatin1Char('\n') + descriptors;
    if (combined.contains(QStringLiteral("LimeSDR Mini"), Qt::CaseInsensitive) ||
        combined.contains(QStringLiteral("Lime Micro"), Qt::CaseInsensitive)) {
        return Ft601UsbProfile::Lime;
    }
    if (combined.contains(QStringLiteral("FTDI SuperSpeed-FIFO Bridge"), Qt::CaseInsensitive) ||
        combined.contains(QRegularExpression(QStringLiteral("iManufacturer\\s+\\d+\\s+FTDI"),
                                             QRegularExpression::CaseInsensitiveOption))) {
        return Ft601UsbProfile::Stock;
    }
    return Ft601UsbProfile::Unknown;
}

using CommandProgressCallback = std::function<void(const QString &, const QString &)>;
using CommandCancelCallback = std::function<bool()>;
using AsyncCommandFinishedCallback = std::function<void(const CommandResult &)>;

CommandResult runCommand(const QString &program, const QStringList &args, int timeoutMs,
                         const CommandProgressCallback &progressCallback = {},
                         const CommandCancelCallback &cancelCallback = {})
{
    QProcess process;
    CommandResult result;

    process.setProgram(program);
    process.setArguments(args);
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start();

    if (!process.waitForStarted(3000)) {
        result.stderrText = process.errorString();
        return result;
    }

    QElapsedTimer elapsed;
    elapsed.start();
    auto collectOutput = [&]() {
        const QString stdoutChunk = QString::fromLocal8Bit(process.readAllStandardOutput());
        const QString stderrChunk = QString::fromLocal8Bit(process.readAllStandardError());
        result.stdoutText += stdoutChunk;
        result.stderrText += stderrChunk;
        if (progressCallback && (!stdoutChunk.isEmpty() || !stderrChunk.isEmpty())) {
            progressCallback(stdoutChunk, stderrChunk);
        }
    };
    while (process.state() != QProcess::NotRunning && elapsed.elapsed() < timeoutMs) {
        const int remainingMs = std::max(1, timeoutMs - static_cast<int>(elapsed.elapsed()));
        process.waitForFinished(std::min(50, remainingMs));
        collectOutput();
        // Procedure actions are disabled by MainWindow::setBusy(). Keep touch,
        // mouse, tab, scroll, and graph-reset input responsive while the
        // synchronous command wrapper continues servicing timers and output.
        QCoreApplication::processEvents(kBusyWaitEventFlags, 25);
        if (process.state() != QProcess::NotRunning && cancelCallback &&
            cancelCallback()) {
            result.cancelled = true;
            break;
        }
    }

    if (result.cancelled) {
        process.kill();
        process.waitForFinished(1000);
        collectOutput();
        result.exitCode = 130;
    } else if (process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(1000);
        collectOutput();
        result.exitCode = 124;
        result.timeout = true;
    } else if (process.exitStatus() == QProcess::NormalExit) {
        result.exitCode = process.exitCode();
    } else {
        result.exitCode = 125;
    }

    collectOutput();
    return result;
}

QString firstMatch(const QString &text, const QString &pattern,
                   QRegularExpression::PatternOptions options = QRegularExpression::NoPatternOption)
{
    const QRegularExpression re(pattern, options);
    const auto match = re.match(text);
    if (!match.hasMatch()) {
        return {};
    }
    return match.captured(1);
}

QString cleanParsedToken(QString token)
{
    token = token.trimmed();
    token.remove(QRegularExpression(QStringLiteral("[,;]+$")));
    if (token == QStringLiteral("-") || token == QStringLiteral("--") ||
        token.compare(QStringLiteral("unknown"), Qt::CaseInsensitive) == 0) {
        return {};
    }
    return token;
}

QString compactLine(QString text)
{
    text.replace('\n', ' ');
    text.replace('\r', ' ');
    return text.simplified();
}

QString outputValue(const QString &text, const QString &key)
{
    const QString pattern = QStringLiteral("(?:^|\\n)%1=([^\\r\\n]+)")
                                .arg(QRegularExpression::escape(key));
    const QRegularExpression re(pattern);
    QString value;
    auto iterator = re.globalMatch(text);
    while (iterator.hasNext()) {
        value = iterator.next().captured(1).trimmed();
    }
    return value;
}

QString tokenValue(const QString &text, const QString &key)
{
    const QString pattern = QStringLiteral("(?:^|\\s)%1=([^\\s]+)")
                                .arg(QRegularExpression::escape(key));
    const QRegularExpression re(pattern);
    QString value;
    auto iterator = re.globalMatch(text);
    while (iterator.hasNext()) {
        value = iterator.next().captured(1).trimmed();
    }
    return value;
}

QString translationDirectory()
{
    const QByteArray env = qgetenv("LIMEJIG_TRANSLATION_DIR");
    if (!env.isEmpty()) {
        return QString::fromLocal8Bit(env);
    }
    return QStringLiteral("/usr/share/limejig/translations");
}

bool isChineseLanguage(const QString &language)
{
    return language == QStringLiteral("zh") || language == QStringLiteral("zh_CN");
}

QString expandUserPath(QString path)
{
    if (path == QStringLiteral("~")) {
        return QDir::homePath();
    }
    if (path.startsWith(QStringLiteral("~/"))) {
        return QDir::homePath() + path.mid(1);
    }
    return path;
}

} // namespace

class PlateauGraphWidget final : public QWidget {
public:
    explicit PlateauGraphWidget(QWidget *parent = nullptr) : QWidget(parent)
    {
        setObjectName(QStringLiteral("plateauGraph"));
        setMinimumHeight(220);
        emptyText = label("No plateau data");
        clearGraph();
    }

    void setEmptyText(const QString &text)
    {
        emptyText = text;
        if (!hasData() && !livePlateau) {
            summaryText = text;
            update();
        }
    }

    void clearGraph(const QString &text = QString())
    {
        levelsDbfs.clear();
        secondaryDbfs.clear();
        temperatures.clear();
        rowNumbers.clear();
        rowAcceptanceCandidates.clear();
        rowHotFlags.clear();
        rowEdgeFlags.clear();
        sourcePath.clear();
        loadedSummaryPath.clear();
        sourceLabel.clear();
        axisLabel = label("RX amplitude dBFS");
        primarySeriesLabel.clear();
        secondarySeriesLabel.clear();
        rfPlateauStatus.clear();
        thermalStabilityStatus.clear();
        temperatureLimitStatus.clear();
        soakContinuityStatus.clear();
        vctcxoStatus.clear();
        tx2LnawStatus.clear();
        tx2LnawEdgeException = false;
        tx2LnawOutlierToleranceUsed = false;
        thermalDetailText.clear();
        haveAcceptanceWindow = false;
        haveEdgeWindow = false;
        haveMaxAcceptanceTemp = false;
        maxAcceptanceTempC = 50.0;
        livePlateau = false;
        runId.clear();
        serial.clear();
        summaryText = text.isEmpty() ? emptyText : text;
        update();
    }

    void beginLivePlateau()
    {
        clearGraph(label("Plateau running; waiting for first row"));
        livePlateau = true;
        sourceLabel = label("LIVE onboard thermal plateau");
        axisLabel = label("Plateau loopback dBFS");
        primarySeriesLabel = QStringLiteral("TX2/LNAW");
        secondarySeriesLabel = QStringLiteral("TX1/LNAH");
        update();
    }

    bool appendLivePlateauRow(int index, double temperature, double tx2, double tx1,
                              bool accepted, bool underTemperature, bool tx2Edge,
                              int hardware, double policyMinimum, double policyMaximum,
                              double maximumTemperature, const QString &progressRunId)
    {
        if (!std::isfinite(tx2) || !std::isfinite(tx1)) {
            return false;
        }
        if (!livePlateau) {
            beginLivePlateau();
        }
        if (!progressRunId.isEmpty()) {
            runId = progressRunId;
        }
        if (std::isfinite(policyMinimum) && std::isfinite(policyMaximum) &&
            policyMinimum < policyMaximum) {
            haveAcceptanceWindow = true;
            acceptanceMinDbfs = policyMinimum;
            acceptanceMaxDbfs = policyMaximum;
            haveEdgeWindow = false;
        } else {
            const QJsonObject policyWindow = policyRfWindow(
                hardware, QStringLiteral("tx2_lnaw_dbfs"));
            haveAcceptanceWindow = numericWindow(
                policyWindow, &acceptanceMinDbfs, &acceptanceMaxDbfs);
            haveEdgeWindow = false;
        }
        if (std::isfinite(maximumTemperature)) {
            haveMaxAcceptanceTemp = true;
            maxAcceptanceTempC = maximumTemperature;
        }

        int position = rowNumbers.indexOf(index);
        if (position < 0) {
            position = rowNumbers.size();
            rowNumbers.append(index);
            levelsDbfs.append(tx2);
            secondaryDbfs.append(tx1);
            temperatures.append(temperature);
            rowAcceptanceCandidates.append(accepted);
            rowHotFlags.append(!underTemperature);
            rowEdgeFlags.append(tx2Edge);
        } else {
            levelsDbfs[position] = tx2;
            secondaryDbfs[position] = tx1;
            temperatures[position] = temperature;
            rowAcceptanceCandidates[position] = accepted;
            rowHotFlags[position] = !underTemperature;
            rowEdgeFlags[position] = tx2Edge;
        }
        if (tx2Edge) {
            tx2LnawStatus = QStringLiteral("edge");
            tx2LnawEdgeException = true;
            rfPlateauStatus = QStringLiteral("warn");
        }

        updatePlateauSummaryText(label("running"));
        summaryText += QStringLiteral("  ") + label("rows %1").arg(rowNumbers.size());
        update();
        return true;
    }

    void finishLivePlateau(const QString &finalStatus)
    {
        if (!livePlateau) {
            return;
        }
        livePlateau = false;
        sourceLabel = label("Onboard thermal plateau");
        if (hasData()) {
            updatePlateauSummaryText(statusLabel(finalStatus));
            summaryText += QStringLiteral("  ") + label("rows %1").arg(rowNumbers.size());
        } else {
            summaryText = finalStatus == QStringLiteral("pass")
                ? label("Plateau completed with no graph rows")
                : label("Plateau stopped before the first graph row");
        }
        update();
    }

    bool isLivePlateau() const
    {
        return livePlateau;
    }

    int plateauRowCount() const
    {
        return rowNumbers.size();
    }

    int plateauEdgeRowCount() const
    {
        return static_cast<int>(std::count(rowEdgeFlags.cbegin(), rowEdgeFlags.cend(), true));
    }

    bool loadLatestBatchGraph()
    {
        const QString root = expandUserPath(QStringLiteral("~/limejig-batch-logs"));
        QVector<QFileInfo> candidates;
        QDirIterator iterator(root, QStringList{QStringLiteral("summary.json")},
                              QDir::Files, QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            candidates.append(QFileInfo(iterator.next()));
        }
        std::sort(candidates.begin(), candidates.end(), [](const QFileInfo &left, const QFileInfo &right) {
            return left.lastModified() > right.lastModified();
        });
        for (const QFileInfo &candidate : candidates) {
            if (loadSummary(candidate.absoluteFilePath())) {
                return true;
            }
        }
        clearGraph();
        return false;
    }

    bool loadSummary(const QString &summaryPath)
    {
        QFile summaryFile(expandUserPath(summaryPath));
        if (!summaryFile.open(QIODevice::ReadOnly)) {
            clearGraph(label("Plateau data missing"));
            return false;
        }

        const QJsonDocument document = QJsonDocument::fromJson(summaryFile.readAll());
        if (!document.isObject()) {
            clearGraph(label("Plateau data missing"));
            return false;
        }

        const QJsonObject object = document.object();
        loadedSummaryPath = QFileInfo(summaryFile).absoluteFilePath();
        if (loadPlateauSummary(object)) {
            return true;
        }
        if (loadRfLoopbackSummary(object)) {
            return true;
        }

        QString rxPath = object.value(QStringLiteral("rx_path")).toString();
        if (rxPath.isEmpty()) {
            clearGraph(label("Plateau data missing"));
            return false;
        }

        rxPath = expandUserPath(rxPath);
        QFile rxFile(rxPath);
        if (!rxFile.open(QIODevice::ReadOnly)) {
            clearGraph(label("RX capture missing"));
            return false;
        }

        const QByteArray bytes = rxFile.readAll();
        QVector<double> buckets = makeBuckets(bytes);
        if (buckets.isEmpty()) {
            clearGraph(label("RX capture missing"));
            return false;
        }

        levelsDbfs = buckets;
        secondaryDbfs.clear();
        temperatures.clear();
        sourcePath = rxPath;
        sourceLabel = QFileInfo(rxPath).fileName();
        axisLabel = label("RX amplitude dBFS");
        primarySeriesLabel.clear();
        secondarySeriesLabel.clear();
        haveAcceptanceWindow = false;
        runId = object.value(QStringLiteral("run_id")).toString();
        serial = object.value(QStringLiteral("serial_guess")).toString();
        updateSummaryText(statusLabel(object.value(QStringLiteral("status")).toString()), false);
        update();
        return true;
    }

    bool hasData() const
    {
        return !levelsDbfs.isEmpty();
    }

    QString summary() const
    {
        return summaryText;
    }

    QString latestTemperatureText() const
    {
        for (auto it = temperatures.crbegin(); it != temperatures.crend(); ++it) {
            if (std::isfinite(*it)) {
                return QStringLiteral("%1 C").arg(*it, 0, 'f', 1);
            }
        }
        return {};
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.fillRect(rect(), QColor(QStringLiteral("#ffffff")));

        const QRect bounds = rect().adjusted(10, 8, -10, -10);
        painter.setPen(QColor(QStringLiteral("#374151")));
        painter.drawText(bounds.left(), bounds.top(), bounds.width(), 32,
                         Qt::AlignLeft | Qt::AlignTop, summaryText);

        const QRect plot = bounds.adjusted(48, 38, -16, -50);
        painter.setPen(QColor(QStringLiteral("#c8cdd5")));
        painter.drawRect(plot);

        if (levelsDbfs.isEmpty()) {
            painter.setPen(QColor(QStringLiteral("#6b7280")));
            painter.drawText(plot, Qt::AlignCenter, emptyText);
            return;
        }

        QVector<double> allValues = levelsDbfs;
        for (const double value : secondaryDbfs) {
            allValues.append(value);
        }
        if (haveAcceptanceWindow) {
            allValues.append(acceptanceMinDbfs);
            allValues.append(acceptanceMaxDbfs);
        }
        if (haveEdgeWindow) {
            allValues.append(edgeMinDbfs);
            allValues.append(edgeMaxDbfs);
        }

        double yMin = *std::min_element(allValues.begin(), allValues.end()) - 3.0;
        double yMax = *std::max_element(allValues.begin(), allValues.end()) + 3.0;
        if (std::abs(yMax - yMin) < 0.1) {
            yMin -= 1.0;
            yMax += 1.0;
        }

        auto xAt = [&](int index, int count) {
            if (count <= 1) {
                return static_cast<double>(plot.center().x());
            }
            return plot.left() + index * static_cast<double>(plot.width()) / (count - 1);
        };
        auto yAt = [&](double value) {
            return plot.top() + (yMax - value) * static_cast<double>(plot.height()) / (yMax - yMin);
        };

        if (haveEdgeWindow) {
            const double top = yAt(edgeMaxDbfs);
            const double bottom = yAt(edgeMinDbfs);
            painter.fillRect(QRectF(plot.left(), top, plot.width(), bottom - top),
                             QColor(QStringLiteral("#fff0c2")));
            painter.setPen(QPen(QColor(QStringLiteral("#c47b00")), 1.0, Qt::DashLine));
            painter.drawLine(QPointF(plot.left(), top), QPointF(plot.right(), top));
            painter.drawLine(QPointF(plot.left(), bottom), QPointF(plot.right(), bottom));
        }

        if (haveAcceptanceWindow) {
            const double top = yAt(acceptanceMaxDbfs);
            const double bottom = yAt(acceptanceMinDbfs);
            painter.fillRect(QRectF(plot.left(), top, plot.width(), bottom - top),
                             QColor(QStringLiteral("#e7f5e7")));
            painter.setPen(QPen(QColor(QStringLiteral("#2f8a45")), 1.0, Qt::DashLine));
            painter.drawLine(QPointF(plot.left(), top), QPointF(plot.right(), top));
            painter.drawLine(QPointF(plot.left(), bottom), QPointF(plot.right(), bottom));
        }

        painter.setPen(QColor(QStringLiteral("#e5e7eb")));
        for (int tick = 0; tick <= 4; ++tick) {
            const double y = plot.top() + tick * static_cast<double>(plot.height()) / 4.0;
            const double value = yMax - tick * (yMax - yMin) / 4.0;
            painter.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
            painter.setPen(QColor(QStringLiteral("#4b5563")));
            painter.drawText(QRectF(bounds.left(), y - 9, 42, 18),
                             Qt::AlignRight | Qt::AlignVCenter,
                             QStringLiteral("%1").arg(value, 0, 'f', 1));
            painter.setPen(QColor(QStringLiteral("#e5e7eb")));
        }

        auto drawSeries = [&](const QVector<double> &values, const QColor &color, const QString &name) {
            if (values.isEmpty()) {
                return;
            }
            painter.setPen(QPen(color, 2.0));
            QPointF previous;
            for (int i = 0; i < values.size(); ++i) {
                const QPointF point(xAt(i, values.size()), yAt(values[i]));
                if (i > 0) {
                    painter.drawLine(previous, point);
                }
                previous = point;
            }

            painter.setBrush(color);
            painter.setPen(color);
            const int pointStep = std::max(1, static_cast<int>(values.size()) / 32);
            for (int i = 0; i < values.size(); i += pointStep) {
                const QPointF point(xAt(i, values.size()), yAt(values[i]));
                painter.drawEllipse(point, 2.5, 2.5);
            }
            if (!name.isEmpty()) {
                const QPointF lastPoint(xAt(values.size() - 1, values.size()), yAt(values.last()));
                painter.drawText(QRectF(lastPoint.x() - 90, lastPoint.y() - 20, 88, 18),
                                 Qt::AlignRight | Qt::AlignVCenter, name);
            }
        };

        drawSeries(levelsDbfs, QColor(QStringLiteral("#1f77b4")), primarySeriesLabel);
        drawSeries(secondaryDbfs, QColor(QStringLiteral("#7b3294")), secondarySeriesLabel);
        drawPlateauPointMarkers(painter, plot, xAt, yAt);

        painter.setBrush(Qt::NoBrush);
        painter.setPen(QColor(QStringLiteral("#4b5563")));
        painter.drawText(QRectF(plot.left(), plot.bottom() + 31, plot.width(), 18),
                         Qt::AlignLeft | Qt::AlignVCenter,
                         axisLabel.isEmpty() ? label("RX amplitude dBFS") : axisLabel);
        painter.drawText(QRectF(plot.left(), plot.bottom() + 31, plot.width(), 18),
                         Qt::AlignRight | Qt::AlignVCenter,
                         sourceLabel.isEmpty() ? QFileInfo(sourcePath).fileName() : sourceLabel);
    }

private:
    static QString label(const char *source)
    {
        return QCoreApplication::translate("MainWindow", source);
    }

    static QString statusLabel(QString status)
    {
        if (status == QStringLiteral("pass")) {
            return label("pass");
        }
        if (status == QStringLiteral("fail")) {
            return label("fail");
        }
        if (status == QStringLiteral("warn")) {
            return label("warn");
        }
        if (status == QStringLiteral("running")) {
            return label("running");
        }
        if (status == QStringLiteral("missing")) {
            return label("missing");
        }
        if (status.isEmpty()) {
            return label("unknown");
        }
        return status;
    }

    void drawPlateauPointMarkers(QPainter &painter, const QRect &plot,
                                 const std::function<double(int, int)> &xAt,
                                 const std::function<double(double)> &yAt) const
    {
        const int count = std::min(levelsDbfs.size(), secondaryDbfs.size());
        if (count <= 0 || temperatures.isEmpty()) {
            return;
        }

        QFont oldFont = painter.font();
        QFont smallFont = oldFont;
        const qreal pointSize = smallFont.pointSizeF();
        if (pointSize > 0.0) {
            smallFont.setPointSizeF(std::max<qreal>(8.0, pointSize * 0.72));
        }
        painter.setFont(smallFont);

        const int labelStep = count <= 16 ? 1 : std::max(1, count / 12);
        for (int i = 0; i < count; ++i) {
            const double x = xAt(i, count);
            const double average = (levelsDbfs[i] + secondaryDbfs[i]) / 2.0;
            const double y = yAt(average);
            const bool accepted = i < rowAcceptanceCandidates.size() && rowAcceptanceCandidates[i];
            const bool hot = i < rowHotFlags.size() && rowHotFlags[i];
            const bool edge = i < rowEdgeFlags.size() && rowEdgeFlags[i];

            painter.setPen(QPen(hot ? QColor(QStringLiteral("#f08c00")) : QColor(QStringLiteral("#374151")), 1.2));
            painter.setBrush(edge ? QColor(QStringLiteral("#f0a000"))
                                  : (accepted ? QColor(QStringLiteral("#2db34a"))
                                              : QColor(QStringLiteral("#d62728"))));
            painter.drawEllipse(QPointF(x, y), 4.0, 4.0);

            if (i % labelStep != 0) {
                continue;
            }
            const int rowNumber = i < rowNumbers.size() ? rowNumbers[i] : i + 1;
            painter.setPen(QColor(QStringLiteral("#4b5563")));
            painter.drawText(QRectF(x - 14.0, plot.bottom() + 3.0, 28.0, 14.0),
                             Qt::AlignCenter, QString::number(rowNumber));
            if (i < temperatures.size() && std::isfinite(temperatures[i])) {
                const double labelY = (i % 2 == 0) ? y - 22.0 : y + 8.0;
                painter.drawText(QRectF(x - 24.0, labelY, 48.0, 14.0),
                                 Qt::AlignCenter,
                                 QStringLiteral("%1C").arg(temperatures[i], 0, 'f', 1));
            }
        }

        if (haveMaxAcceptanceTemp) {
            painter.setPen(QColor(QStringLiteral("#4b5563")));
            painter.drawText(QRectF(plot.left(), plot.bottom() + 18.0, plot.width(), 16.0),
                             Qt::AlignLeft | Qt::AlignVCenter,
                             label("max temp %1 C").arg(maxAcceptanceTempC, 0, 'f', 1));
        }
        painter.setFont(oldFont);
    }

    bool loadPlateauSummary(const QJsonObject &object)
    {
        QJsonArray rows = object.value(QStringLiteral("plateau_rows")).toArray();
        const QJsonObject plateau = object.value(QStringLiteral("plateau")).toObject();
        if (rows.isEmpty()) {
            rows = plateau.value(QStringLiteral("rows")).toArray();
        }
        if (rows.isEmpty()) {
            return false;
        }

        QVector<double> tx2;
        QVector<double> tx1;
        QVector<double> temps;
        QVector<int> parsedRowNumbers;
        QVector<bool> parsedAcceptanceCandidates;
        QVector<bool> parsedHotFlags;
        QVector<bool> parsedEdgeFlags;

        QJsonObject gate = object.value(QStringLiteral("plateau_gate")).toObject();
        if (gate.isEmpty()) {
            gate = plateau.value(QStringLiteral("gate")).toObject();
        }
        QJsonObject evidence = gate.value(QStringLiteral("evidence")).toObject();
        const int plateauHardware = object.value(QStringLiteral("hardware")).toInt(
            evidence.value(QStringLiteral("hw")).toInt(-1));
        const QJsonValue maxTempValue = evidence.value(QStringLiteral("max_acceptance_temp_c"));
        haveMaxAcceptanceTemp = maxTempValue.isDouble();
        maxAcceptanceTempC = haveMaxAcceptanceTemp ? maxTempValue.toDouble() : 50.0;
        for (const QJsonValue &value : rows) {
            if (!value.isObject()) {
                continue;
            }
            const QJsonObject row = value.toObject();
            const QJsonValue tx2Value = row.value(QStringLiteral("tx2_lnaw_dbfs"));
            const QJsonValue tx1Value = row.value(QStringLiteral("tx1_lnah_dbfs"));
            if (!tx2Value.isDouble() || !tx1Value.isDouble()) {
                continue;
            }
            tx2.append(tx2Value.toDouble());
            tx1.append(tx1Value.toDouble());
            parsedRowNumbers.append(row.value(QStringLiteral("idx")).toInt(tx2.size()));
            if (row.contains(QStringLiteral("rf_under_temp_candidate"))) {
                parsedAcceptanceCandidates.append(row.value(QStringLiteral("rf_under_temp_candidate")).toBool(false));
            } else if (row.contains(QStringLiteral("rf_acceptance_candidate"))) {
                parsedAcceptanceCandidates.append(row.value(QStringLiteral("rf_acceptance_candidate")).toBool(false));
            } else {
                parsedAcceptanceCandidates.append(row.value(QStringLiteral("acceptance_candidate")).toBool(false));
            }
            const bool legacyEdge =
                row.value(QStringLiteral("tx2_lnaw_edge_exception")).toBool(false) ||
                row.value(QStringLiteral("tx2_lnaw_status")).toString() == QStringLiteral("edge") ||
                row.value(QStringLiteral("rf_policy_status")).toString() == QStringLiteral("edge");
            double tx2Minimum = 0.0;
            double tx2Maximum = 0.0;
            double tx1Minimum = 0.0;
            double tx1Maximum = 0.0;
            const bool nowConfirmedHw7Range = plateauHardware == 7 &&
                numericWindow(policyRfWindow(7, QStringLiteral("tx2_lnaw_dbfs")),
                              &tx2Minimum, &tx2Maximum) &&
                numericWindow(policyRfWindow(7, QStringLiteral("tx1_lnah_dbfs")),
                              &tx1Minimum, &tx1Maximum) &&
                tx2Value.toDouble() >= tx2Minimum && tx2Value.toDouble() <= tx2Maximum &&
                tx1Value.toDouble() >= tx1Minimum && tx1Value.toDouble() <= tx1Maximum;
            parsedEdgeFlags.append(
                row.value(QStringLiteral("tx2_lnaw_tolerated_outlier")).toBool(false) ||
                (legacyEdge && !nowConfirmedHw7Range));
            const QJsonValue tempValue = row.value(QStringLiteral("temp_c"));
            if (tempValue.isDouble()) {
                const double temp = tempValue.toDouble();
                temps.append(temp);
                if (row.contains(QStringLiteral("temp_threshold_pass"))) {
                    parsedHotFlags.append(!row.value(QStringLiteral("temp_threshold_pass")).toBool(false));
                } else {
                    parsedHotFlags.append(haveMaxAcceptanceTemp && temp >= maxAcceptanceTempC);
                }
            } else {
                temps.append(std::numeric_limits<double>::quiet_NaN());
                parsedHotFlags.append(false);
            }
        }
        if (tx2.isEmpty() || tx1.isEmpty()) {
            return false;
        }

        livePlateau = false;
        levelsDbfs = tx2;
        secondaryDbfs = tx1;
        temperatures = temps;
        rowNumbers = parsedRowNumbers;
        rowAcceptanceCandidates = parsedAcceptanceCandidates;
        rowHotFlags = parsedHotFlags;
        rowEdgeFlags = parsedEdgeFlags;
        sourcePath = object.value(QStringLiteral("plateau_tsv")).toString();
        if (sourcePath.isEmpty()) {
            sourcePath = plateau.value(QStringLiteral("path")).toString();
        }
        sourceLabel = label("Onboard thermal plateau");
        axisLabel = label("Plateau loopback dBFS");
        primarySeriesLabel = QStringLiteral("TX2/LNAW");
        secondarySeriesLabel = QStringLiteral("TX1/LNAH");
        runId = object.value(QStringLiteral("run_id")).toString();
        serial = object.value(QStringLiteral("serial_guess")).toString();
        rfPlateauStatus = object.value(QStringLiteral("rf_plateau_status")).toString();
        if (rfPlateauStatus.isEmpty()) {
            rfPlateauStatus = evidence.value(QStringLiteral("rf_plateau_status")).toString();
        }
        tx2LnawStatus = object.value(QStringLiteral("tx2_lnaw_status")).toString();
        if (tx2LnawStatus.isEmpty()) {
            tx2LnawStatus = evidence.value(QStringLiteral("tx2_lnaw_status")).toString();
        }
        if (plateauHardware == 7 && tx2LnawStatus == QStringLiteral("edge")) {
            tx2LnawStatus = QStringLiteral("pass");
        }
        tx2LnawEdgeException =
            object.value(QStringLiteral("tx2_lnaw_edge_exception")).toBool(false) ||
            evidence.value(QStringLiteral("tx2_lnaw_edge_exception")).toBool(false);
        if (plateauHardware == 7) {
            tx2LnawEdgeException = false;
        }
        tx2LnawOutlierToleranceUsed =
            object.value(QStringLiteral("tx2_lnaw_outlier_tolerance_used")).toBool(false) ||
            evidence.value(QStringLiteral("tx2_lnaw_outlier_tolerance_used")).toBool(false);
        const int stableNeeded = evidence.value(QStringLiteral("stable_needed")).toInt(
            object.value(QStringLiteral("stable_needed")).toInt(3));
        const int bestUnderTempRf = evidence.value(QStringLiteral("best_stable_under_temp_rf_rows")).toInt(-1);
        const int bestLegacyAccepted = evidence.value(QStringLiteral("best_stable_acceptance_rows")).toInt(-1);
        if (tx2LnawOutlierToleranceUsed || tx2LnawEdgeException ||
            tx2LnawStatus == QStringLiteral("edge")) {
            rfPlateauStatus = QStringLiteral("warn");
        } else if (bestUnderTempRf >= stableNeeded || (bestUnderTempRf < 0 && bestLegacyAccepted >= stableNeeded)) {
            rfPlateauStatus = QStringLiteral("pass");
        } else if (bestUnderTempRf >= 0 || bestLegacyAccepted >= 0) {
            rfPlateauStatus = QStringLiteral("fail");
        }
        thermalStabilityStatus = object.value(QStringLiteral("thermal_stability_status")).toString();
        if (thermalStabilityStatus.isEmpty()) {
            thermalStabilityStatus = evidence.value(QStringLiteral("thermal_stability_status")).toString();
        }
        if (thermalStabilityStatus.isEmpty() && object.contains(QStringLiteral("temperature_stable"))) {
            thermalStabilityStatus = object.value(QStringLiteral("temperature_stable")).toBool(false)
                ? QStringLiteral("pass")
                : QStringLiteral("fail");
        }
        temperatureLimitStatus = object.value(QStringLiteral("temperature_threshold_status")).toString();
        if (temperatureLimitStatus.isEmpty()) {
            temperatureLimitStatus = evidence.value(QStringLiteral("temperature_threshold_status")).toString();
        }
        soakContinuityStatus = object.value(QStringLiteral("soak_continuity_status")).toString();
        if (soakContinuityStatus.isEmpty()) {
            soakContinuityStatus = evidence.value(QStringLiteral("soak_continuity_status")).toString();
        }
        vctcxoStatus = object.value(QStringLiteral("vctcxo_status")).toString();
        if (vctcxoStatus.isEmpty()) {
            vctcxoStatus = legacyVctcxoStatus(object);
        }
        thermalDetailText.clear();
        const QJsonValue thermalSlope = evidence.value(QStringLiteral("thermal_slope_c_per_min"));
        const QJsonValue thermalSpan = evidence.value(QStringLiteral("thermal_window_span_c"));
        const QJsonValue thermalHigh = evidence.value(QStringLiteral("thermal_high_temp_c"));
        if (thermalSlope.isDouble() && thermalSpan.isDouble() && thermalHigh.isDouble()) {
            thermalDetailText = label("thermal slope %1 C/min span %2 C high %3 C")
                                    .arg(thermalSlope.toDouble(), 0, 'f', 2)
                                    .arg(thermalSpan.toDouble(), 0, 'f', 1)
                                    .arg(thermalHigh.toDouble(), 0, 'f', 1);
        }
        if (rfPlateauStatus.isEmpty()) {
            int bestRun = 0;
            int run = 0;
            for (const bool accepted : parsedAcceptanceCandidates) {
                run = accepted ? run + 1 : 0;
                bestRun = std::max(bestRun, run);
            }
            rfPlateauStatus = bestRun >= 3 ? QStringLiteral("pass") : QStringLiteral("fail");
        }
        if (temperatureLimitStatus.isEmpty()) {
            bool haveFiniteTemp = false;
            bool hot = false;
            for (int i = 0; i < temps.size(); ++i) {
                if (std::isfinite(temps[i])) {
                    haveFiniteTemp = true;
                    hot = hot || (i < parsedHotFlags.size() && parsedHotFlags[i]);
                }
            }
            temperatureLimitStatus = haveFiniteTemp
                ? (hot ? QStringLiteral("fail") : QStringLiteral("pass"))
                : QStringLiteral("missing");
        }
        if (soakContinuityStatus.isEmpty()) {
            bool haveFiniteTemp = false;
            bool missingTemp = false;
            for (const double temp : temps) {
                if (std::isfinite(temp)) {
                    haveFiniteTemp = true;
                } else {
                    missingTemp = true;
                }
            }
            soakContinuityStatus = haveFiniteTemp
                ? (missingTemp ? QStringLiteral("fail") : QStringLiteral("pass"))
                : QStringLiteral("missing");
        }

        QJsonObject window =
            evidence.value(QStringLiteral("tx2_lnaw_acceptance_window_dbfs")).toObject();
        if (window.isEmpty()) {
            window = object.value(QStringLiteral("tx2_lnaw_acceptance_window_dbfs")).toObject();
        }
        if (window.isEmpty()) {
            window = evidence.value(QStringLiteral("window_dbfs")).toObject();
        }
        if (window.isEmpty()) {
            window = object.value(QStringLiteral("window_dbfs")).toObject();
        }
        haveAcceptanceWindow = window.value(QStringLiteral("min")).isDouble() &&
                               window.value(QStringLiteral("max")).isDouble();
        if (haveAcceptanceWindow) {
            acceptanceMinDbfs = window.value(QStringLiteral("min")).toDouble();
            acceptanceMaxDbfs = window.value(QStringLiteral("max")).toDouble();
        }
        const QJsonObject currentPolicyWindow =
            policyRfWindow(plateauHardware, QStringLiteral("tx2_lnaw_dbfs"));
        if (numericWindow(currentPolicyWindow, &acceptanceMinDbfs, &acceptanceMaxDbfs)) {
            haveAcceptanceWindow = true;
        }
        QJsonObject edgeWindow = evidence.value(QStringLiteral("tx2_lnaw_edge_window_dbfs")).toObject();
        if (edgeWindow.isEmpty()) {
            edgeWindow = object.value(QStringLiteral("tx2_lnaw_edge_window_dbfs")).toObject();
        }
        haveEdgeWindow = edgeWindow.value(QStringLiteral("min")).isDouble() &&
                         edgeWindow.value(QStringLiteral("max")).isDouble();
        if (haveEdgeWindow) {
            edgeMinDbfs = edgeWindow.value(QStringLiteral("min")).toDouble();
            edgeMaxDbfs = edgeWindow.value(QStringLiteral("max")).toDouble();
        }
        if (plateauHardware == 7) {
            haveEdgeWindow = false;
        }

        QString status = object.value(QStringLiteral("plateau_status")).toString();
        if (status.isEmpty()) {
            status = plateau.value(QStringLiteral("status")).toString();
        }
        if (status.isEmpty()) {
            status = object.value(QStringLiteral("status")).toString();
        }
        updatePlateauSummaryText(statusLabel(status));
        update();
        return true;
    }

    bool loadRfLoopbackSummary(const QJsonObject &object)
    {
        const QJsonArray loopback = object.value(QStringLiteral("rf_loopback")).toArray();
        if (loopback.isEmpty()) {
            return false;
        }

        QVector<double> values;
        values.reserve(loopback.size());
        for (const QJsonValue &value : loopback) {
            if (!value.isObject()) {
                continue;
            }
            const QJsonObject entry = value.toObject();
            if (entry.contains(QStringLiteral("dbfs")) && entry.value(QStringLiteral("dbfs")).isDouble()) {
                values.append(entry.value(QStringLiteral("dbfs")).toDouble());
            }
        }
        if (values.isEmpty()) {
            return false;
        }

        livePlateau = false;
        levelsDbfs = values;
        secondaryDbfs.clear();
        temperatures.clear();
        rowNumbers.clear();
        rowAcceptanceCandidates.clear();
        rowHotFlags.clear();
        rowEdgeFlags.clear();
        rfPlateauStatus.clear();
        thermalStabilityStatus.clear();
        temperatureLimitStatus.clear();
        soakContinuityStatus.clear();
        vctcxoStatus.clear();
        tx2LnawStatus.clear();
        tx2LnawEdgeException = false;
        tx2LnawOutlierToleranceUsed = false;
        thermalDetailText.clear();
        sourcePath.clear();
        sourceLabel = label("LimeQuickTest RF loopback");
        axisLabel = label("RF loopback peak dBFS");
        primarySeriesLabel.clear();
        secondarySeriesLabel.clear();
        haveAcceptanceWindow = false;
        haveEdgeWindow = false;
        haveMaxAcceptanceTemp = false;
        maxAcceptanceTempC = 50.0;
        runId = object.value(QStringLiteral("run_id")).toString();
        serial = object.value(QStringLiteral("serial_guess")).toString();
        QString status = object.value(QStringLiteral("rf_loopback_status")).toString();
        if (status.isEmpty()) {
            status = object.value(QStringLiteral("status")).toString();
        }
        updateSummaryText(statusLabel(status), true);
        update();
        return true;
    }

    QString legacyVctcxoStatus(const QJsonObject &object) const
    {
        if (object.value(QStringLiteral("hardware")).toInt(-1) != 7) {
            return {};
        }
        QString runDir = object.value(QStringLiteral("run_dir")).toString();
        QDir directory(expandUserPath(runDir));
        if (!directory.exists() && !loadedSummaryPath.isEmpty()) {
            directory = QFileInfo(loadedSummaryPath).dir();
        }
        bool sawPass = false;
        const QStringList logs = directory.entryList(
            QStringList{QStringLiteral("limequicktest-*.log")}, QDir::Files, QDir::Name);
        for (const QString &name : logs) {
            QFile file(directory.filePath(name));
            if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
                continue;
            }
            const QString text = QString::fromUtf8(file.readAll());
            const QString legacy = firstMatch(
                text,
                QStringLiteral("VCTCXO\\s+test.*?Results\\s*:[^\\r\\n]*-\\s*(PASSED|FAILED)"),
                QRegularExpression::CaseInsensitiveOption |
                    QRegularExpression::DotMatchesEverythingOption);
            if (legacy.compare(QStringLiteral("FAILED"), Qt::CaseInsensitive) == 0) {
                return QStringLiteral("bom_exception");
            }
            sawPass = sawPass || legacy.compare(QStringLiteral("PASSED"), Qt::CaseInsensitive) == 0;
        }
        return sawPass ? QStringLiteral("pass") : QString();
    }

    QVector<double> allDisplayedValues() const
    {
        QVector<double> values = levelsDbfs;
        for (const double value : secondaryDbfs) {
            values.append(value);
        }
        return values;
    }

    void updatePlateauSummaryText(const QString &statusText)
    {
        QVector<double> values = allDisplayedValues();
        double minValue = *std::min_element(values.begin(), values.end());
        double maxValue = *std::max_element(values.begin(), values.end());
        double sum = 0.0;
        for (const double value : values) {
            sum += value;
        }
        const double average = sum / static_cast<double>(values.size());

        QString tempText = label("temp missing");
        QVector<double> finiteTemps;
        for (const double temp : temperatures) {
            if (std::isfinite(temp)) {
                finiteTemps.append(temp);
            }
        }
        if (!finiteTemps.isEmpty()) {
            const double minTemp = *std::min_element(finiteTemps.begin(), finiteTemps.end());
            const double maxTemp = *std::max_element(finiteTemps.begin(), finiteTemps.end());
            tempText = QStringLiteral("%1..%2 C").arg(minTemp, 0, 'f', 1).arg(maxTemp, 0, 'f', 1);
        }
        summaryText = label("%1 / %2 / %3  plateau avg %4 dBFS  span %5..%6 dBFS  temp %7")
                          .arg(runId.isEmpty() ? label("latest onboard plateau") : runId,
                               statusText,
                               serial.isEmpty() ? label("unknown serial") : serial)
                          .arg(average, 0, 'f', 1)
                          .arg(minValue, 0, 'f', 1)
                          .arg(maxValue, 0, 'f', 1)
                          .arg(tempText);
        if (!rfPlateauStatus.isEmpty() || !thermalStabilityStatus.isEmpty() || !soakContinuityStatus.isEmpty()) {
            summaryText += QStringLiteral("  ");
            summaryText += label("RF %1 thermal %2 USB %3")
                               .arg(statusLabel(rfPlateauStatus),
                                    statusLabel(thermalStabilityStatus),
                                    statusLabel(soakContinuityStatus));
        }
        if (!vctcxoStatus.isEmpty() && vctcxoStatus != QStringLiteral("missing")) {
            summaryText += QStringLiteral("  ");
            summaryText += vctcxoStatus == QStringLiteral("bom_exception")
                ? label("VCTCXO BOM exception (not a failure)")
                : label("VCTCXO %1").arg(statusLabel(vctcxoStatus));
        }
        if (tx2LnawEdgeException || tx2LnawStatus == QStringLiteral("edge")) {
            summaryText += QStringLiteral("  ");
            summaryText += label("TX2/LNAW edge margin (not a DUT failure)");
        }
        if (tx2LnawOutlierToleranceUsed) {
            summaryText += QStringLiteral("  ");
            summaryText += label("TX2/LNAW single outlier tolerated (not a DUT failure)");
        }
        if (!thermalDetailText.isEmpty()) {
            summaryText += QStringLiteral("  ");
            summaryText += thermalDetailText;
        }
    }

    void updateSummaryText(const QString &statusText, bool rfLoopback)
    {
        QVector<double> values = allDisplayedValues();
        double minValue = std::numeric_limits<double>::infinity();
        double maxValue = -std::numeric_limits<double>::infinity();
        double sum = 0.0;
        for (const double value : values) {
            minValue = std::min(minValue, value);
            maxValue = std::max(maxValue, value);
            sum += value;
        }
        const double average = sum / static_cast<double>(values.size());
        const char *summaryTemplate = rfLoopback
            ? "%1 / %2 / %3  RF avg %4 dBFS  span %5..%6 dBFS"
            : "%1 / %2 / %3  avg %4 dBFS  span %5..%6 dBFS";
        summaryText = label(summaryTemplate)
                          .arg(runId.isEmpty() ? (rfLoopback ? label("latest RF loopback") : label("latest batch RX")) : runId,
                               statusText,
                               serial.isEmpty() ? label("unknown serial") : serial)
                          .arg(average, 0, 'f', 1)
                          .arg(minValue, 0, 'f', 1)
                          .arg(maxValue, 0, 'f', 1);
    }

    static QVector<double> makeBuckets(const QByteArray &bytes)
    {
        const int sampleWords = bytes.size() / 2;
        if (sampleWords <= 0) {
            return {};
        }

        const int bucketCount = std::min(96, std::max(8, sampleWords / 512));
        QVector<double> buckets;
        buckets.reserve(bucketCount);
        for (int bucket = 0; bucket < bucketCount; ++bucket) {
            const int first = bucket * sampleWords / bucketCount;
            const int last = (bucket + 1) * sampleWords / bucketCount;
            long double sumSquares = 0.0;
            int count = 0;
            for (int word = first; word < last; ++word) {
                const int offset = word * 2;
                const auto lo = static_cast<unsigned char>(bytes[offset]);
                const auto hi = static_cast<unsigned char>(bytes[offset + 1]);
                const auto sample = static_cast<qint16>(lo | (hi << 8));
                const double normalized = static_cast<double>(sample) / 32768.0;
                sumSquares += normalized * normalized;
                ++count;
            }
            if (count == 0) {
                continue;
            }
            const double rms = std::sqrt(static_cast<double>(sumSquares / count));
            buckets.append(20.0 * std::log10(std::max(rms, 1.0e-6)));
        }
        return buckets;
    }

    QVector<double> levelsDbfs;
    QVector<double> secondaryDbfs;
    QVector<double> temperatures;
    QVector<int> rowNumbers;
    QVector<bool> rowAcceptanceCandidates;
    QVector<bool> rowHotFlags;
    QVector<bool> rowEdgeFlags;
    QString emptyText;
    QString summaryText;
    QString sourcePath;
    QString loadedSummaryPath;
    QString sourceLabel;
    QString axisLabel;
    QString primarySeriesLabel;
    QString secondarySeriesLabel;
    QString rfPlateauStatus;
    QString thermalStabilityStatus;
    QString temperatureLimitStatus;
    QString soakContinuityStatus;
    QString vctcxoStatus;
    QString tx2LnawStatus;
    QString thermalDetailText;
    QString runId;
    QString serial;
    bool haveAcceptanceWindow = false;
    double acceptanceMinDbfs = 0.0;
    double acceptanceMaxDbfs = 0.0;
    bool haveEdgeWindow = false;
    double edgeMinDbfs = 0.0;
    double edgeMaxDbfs = 0.0;
    bool haveMaxAcceptanceTemp = false;
    double maxAcceptanceTempC = 50.0;
    bool tx2LnawEdgeException = false;
    bool tx2LnawOutlierToleranceUsed = false;
    bool livePlateau = false;
};

class CurrentGraphWidget final : public QWidget {
public:
    static constexpr double kMaximumTimelineSeconds = 30.0 * 60.0;

    explicit CurrentGraphWidget(QWidget *parent = nullptr) : QWidget(parent)
    {
        setObjectName(QStringLiteral("currentGraph"));
        setMinimumHeight(220);
        setCursor(Qt::PointingHandCursor);
        setToolTip(label("While DUT 5V is on, click the graph to clear its history and continue plotting"));
        emptyText = label("No 5V current profile data");
        clearGraph();
    }

    void setEmptyText(const QString &text)
    {
        emptyText = text;
        if (!hasData()) {
            summaryText = text;
            update();
        }
    }

    void retranslate()
    {
        setToolTip(label("While DUT 5V is on, click the graph to clear its history and continue plotting"));
        updateSummaryText();
        update();
    }

    void clearGraph(const QString &text = QString())
    {
        currentMa.clear();
        busMv.clear();
        powerMw.clear();
        elapsedSeconds.clear();
        faultSamples.clear();
        alertSamples.clear();
        cm5FaultSamples.clear();
        plateauStartSeconds.clear();
        plateauEndSeconds.clear();
        activePlateauMarker = -1;
        status.clear();
        stage.clear();
        dutId.clear();
        sourceLabel.clear();
        live = false;
        displayStartMs = 0;
        traceStartedAt = {};
        averageCurrentMa = std::numeric_limits<double>::quiet_NaN();
        averageBusMv = std::numeric_limits<double>::quiet_NaN();
        summaryText = text.isEmpty() ? emptyText : text;
        update();
    }

    void beginLiveTrace(const QString &id, qint64 nowMs)
    {
        clearGraph();
        live = true;
        status = QStringLiteral("live");
        stage = QStringLiteral("live");
        dutId = id;
        sourceLabel = label("LIVE");
        displayStartMs = nowMs;
        traceStartedAt = QDateTime::currentDateTime();
        updateSummaryText();
        update();
    }

    void appendLiveSample(qint64 nowMs, double current, double bus, double power,
                          bool fault, bool alert, bool cm5Fault)
    {
        if (!live || !std::isfinite(current)) {
            return;
        }
        if (displayStartMs <= 0 || nowMs < displayStartMs) {
            displayStartMs = nowMs;
        }
        const double elapsed = static_cast<double>(nowMs - displayStartMs) / 1000.0;
        currentMa.append(current);
        busMv.append(bus);
        powerMw.append(power);
        elapsedSeconds.append(elapsed);
        faultSamples.append(fault);
        alertSamples.append(alert);
        cm5FaultSamples.append(cm5Fault);

        averageCurrentMa = finiteAverage(currentMa);
        averageBusMv = finiteAverage(busMv);
        updateSummaryText();
        update();
    }

    void endLiveTrace(const QString &finalStatus)
    {
        if (activePlateauMarker >= 0 && activePlateauMarker < plateauEndSeconds.size()) {
            plateauEndSeconds[activePlateauMarker] = std::max(
                plateauStartSeconds.value(activePlateauMarker), latestElapsedSeconds());
            activePlateauMarker = -1;
        }
        live = false;
        status = finalStatus;
        updateSummaryText();
        update();
    }

    void beginPlateauMarker(qint64 nowMs)
    {
        if (!live || activePlateauMarker >= 0) {
            return;
        }
        const double start = relativeElapsedSeconds(nowMs);
        plateauStartSeconds.append(start);
        plateauEndSeconds.append(std::numeric_limits<double>::quiet_NaN());
        activePlateauMarker = plateauStartSeconds.size() - 1;
        updateSummaryText();
        update();
    }

    void endPlateauMarker(qint64 nowMs)
    {
        if (activePlateauMarker < 0 || activePlateauMarker >= plateauEndSeconds.size()) {
            return;
        }
        plateauEndSeconds[activePlateauMarker] = std::max(
            plateauStartSeconds.value(activePlateauMarker), relativeElapsedSeconds(nowMs));
        activePlateauMarker = -1;
        updateSummaryText();
        update();
    }

    bool plateauMarkerActive() const
    {
        return activePlateauMarker >= 0;
    }

    int plateauMarkerCount() const
    {
        return plateauStartSeconds.size();
    }

    bool isLive() const
    {
        return live;
    }

    int sampleCount() const
    {
        return currentMa.size();
    }

    double recentAverageCurrentMa(int maximumSamples) const
    {
        if (currentMa.isEmpty() || maximumSamples <= 0) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        const qsizetype first = std::max<qsizetype>(0, currentMa.size() - maximumSamples);
        double sum = 0.0;
        int count = 0;
        for (int index = first; index < currentMa.size(); ++index) {
            if (std::isfinite(currentMa.at(index))) {
                sum += currentMa.at(index);
                ++count;
            }
        }
        return count > 0 ? sum / static_cast<double>(count)
                         : std::numeric_limits<double>::quiet_NaN();
    }

    double recentMaximumCurrentMa(int maximumSamples) const
    {
        if (currentMa.isEmpty() || maximumSamples <= 0) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        const qsizetype first = std::max<qsizetype>(0, currentMa.size() - maximumSamples);
        double maximum = -std::numeric_limits<double>::infinity();
        for (int index = first; index < currentMa.size(); ++index) {
            maximum = std::max(maximum, currentMa.at(index));
        }
        return maximum;
    }

    double recentAverageBusMv(int maximumSamples) const
    {
        if (busMv.isEmpty() || maximumSamples <= 0) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        const qsizetype first = std::max<qsizetype>(0, busMv.size() - maximumSamples);
        double sum = 0.0;
        int count = 0;
        for (int index = first; index < busMv.size(); ++index) {
            if (std::isfinite(busMv.at(index))) {
                sum += busMv.at(index);
                ++count;
            }
        }
        return count > 0 ? sum / static_cast<double>(count)
                         : std::numeric_limits<double>::quiet_NaN();
    }

    bool recentPowerFault(int maximumSamples) const
    {
        if (maximumSamples <= 0) {
            return false;
        }
        const qsizetype first = std::max<qsizetype>(0, faultSamples.size() - maximumSamples);
        for (int index = first; index < faultSamples.size(); ++index) {
            if (faultSamples.at(index) || cm5FaultSamples.value(index, false)) {
                return true;
            }
        }
        return false;
    }

    void setResetCallback(std::function<void()> callback)
    {
        resetCallback = std::move(callback);
    }

    double latestElapsedSeconds() const
    {
        return elapsedSeconds.isEmpty() ? 0.0 : elapsedSeconds.last();
    }

    void resetLiveTrace()
    {
        if (!live) {
            return;
        }
        const bool plateauWasActive = activePlateauMarker >= 0;
        currentMa.clear();
        busMv.clear();
        powerMw.clear();
        elapsedSeconds.clear();
        faultSamples.clear();
        alertSamples.clear();
        cm5FaultSamples.clear();
        plateauStartSeconds.clear();
        plateauEndSeconds.clear();
        activePlateauMarker = -1;
        averageCurrentMa = std::numeric_limits<double>::quiet_NaN();
        averageBusMv = std::numeric_limits<double>::quiet_NaN();
        displayStartMs = QDateTime::currentMSecsSinceEpoch();
        traceStartedAt = QDateTime::currentDateTime();
        sourceLabel = label("LIVE");
        if (plateauWasActive) {
            plateauStartSeconds.append(0.0);
            plateauEndSeconds.append(std::numeric_limits<double>::quiet_NaN());
            activePlateauMarker = 0;
        }
        updateSummaryText();
        update();
    }

    QString saveLiveTrace(const QString &outputRoot, const QString &stopReason,
                          const QString &finalPower, int intervalMs)
    {
        if (currentMa.isEmpty()) {
            return {};
        }

        QString safeId = dutId.trimmed();
        safeId.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]+")), QStringLiteral("-"));
        safeId = safeId.left(64).remove(QRegularExpression(QStringLiteral("^-+|-+$")));
        if (safeId.isEmpty()) {
            safeId = QStringLiteral("dut");
        }
        QDir root(expandUserPath(outputRoot));
        if (!root.mkpath(QStringLiteral("."))) {
            return {};
        }
        QString runName = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz")) +
                          QStringLiteral("-current-") + safeId;
        int suffix = 2;
        while (root.exists(runName)) {
            runName = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz")) +
                      QStringLiteral("-current-") + safeId + QStringLiteral("-%1").arg(suffix++);
        }
        if (!root.mkdir(runName)) {
            return {};
        }
        QDir runDirectory(root.filePath(runName));
        const QString logPath = runDirectory.filePath(QStringLiteral("current-profile.log"));
        const QString summaryPath = runDirectory.filePath(QStringLiteral("summary.json"));

        QFile logFile(logPath);
        if (!logFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
            return {};
        }
        QTextStream logStream(&logFile);
        logStream << "[live-current] interval_ms=" << intervalMs
                  << " stop_reason=" << stopReason << " final_power=" << finalPower << '\n';

        QJsonArray samples;
        for (int index = 0; index < currentMa.size(); ++index) {
            QJsonObject sample;
            sample.insert(QStringLiteral("index"), index);
            sample.insert(QStringLiteral("elapsed_ms"), elapsedSeconds.value(index) * 1000.0);
            sample.insert(QStringLiteral("current_ma"), currentMa.value(index));
            sample.insert(QStringLiteral("bus_mv"), busMv.value(index));
            sample.insert(QStringLiteral("power_mw"), powerMw.value(index));
            sample.insert(QStringLiteral("fault"), faultSamples.value(index) ? 1 : 0);
            sample.insert(QStringLiteral("alert"), alertSamples.value(index) ? 1 : 0);
            sample.insert(QStringLiteral("cm5_usb_fault"), cm5FaultSamples.value(index) ? 1 : 0);
            samples.append(sample);
            logStream << "sample=" << index
                      << " elapsed_ms=" << QString::number(elapsedSeconds.value(index) * 1000.0, 'f', 0)
                      << " current_ma=" << QString::number(currentMa.value(index), 'f', 3)
                      << " bus_mv=" << QString::number(busMv.value(index), 'f', 3)
                      << " power_mw=" << QString::number(powerMw.value(index), 'f', 3)
                      << " fault=" << (faultSamples.value(index) ? 1 : 0)
                      << " alert=" << (alertSamples.value(index) ? 1 : 0)
                      << " cm5_usb_fault=" << (cm5FaultSamples.value(index) ? 1 : 0) << '\n';
        }
        logFile.close();

        const auto currentLimits = std::minmax_element(currentMa.begin(), currentMa.end());
        QJsonObject facts;
        facts.insert(QStringLiteral("dut_id"), dutId);
        facts.insert(QStringLiteral("live_capture"), true);
        facts.insert(QStringLiteral("profile_stage"), QStringLiteral("live"));
        facts.insert(QStringLiteral("interval_ms"), intervalMs);
        facts.insert(QStringLiteral("profile_samples"), currentMa.size());
        facts.insert(QStringLiteral("current_avg_ma"), finiteAverage(currentMa));
        facts.insert(QStringLiteral("current_min_ma"), *currentLimits.first);
        facts.insert(QStringLiteral("current_max_ma"), *currentLimits.second);
        facts.insert(QStringLiteral("bus_avg_mv"), finiteAverage(busMv));
        facts.insert(QStringLiteral("power_avg_mw"), finiteAverage(powerMw));
        facts.insert(QStringLiteral("fault_samples"), std::count(faultSamples.begin(), faultSamples.end(), true));
        facts.insert(QStringLiteral("alert_samples"), std::count(alertSamples.begin(), alertSamples.end(), true));
        facts.insert(QStringLiteral("cm5_usb_fault_samples"),
                     std::count(cm5FaultSamples.begin(), cm5FaultSamples.end(), true));
        facts.insert(QStringLiteral("trace_started_at"), traceStartedAt.toString(Qt::ISODateWithMs));
        facts.insert(QStringLiteral("trace_stopped_at"), QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
        facts.insert(QStringLiteral("stop_reason"), stopReason);
        facts.insert(QStringLiteral("final_power"), finalPower);

        QJsonObject summary;
        summary.insert(QStringLiteral("profile_type"), QStringLiteral("dut_5v_current"));
        summary.insert(QStringLiteral("status"), status.isEmpty() ? QStringLiteral("pass") : status);
        summary.insert(QStringLiteral("run_dir"), runDirectory.absolutePath());
        summary.insert(QStringLiteral("log_path"), logPath);
        summary.insert(QStringLiteral("facts"), facts);
        summary.insert(QStringLiteral("current_samples"), samples);
        QJsonArray markers;
        for (int index = 0; index < plateauStartSeconds.size(); ++index) {
            QJsonObject marker;
            marker.insert(QStringLiteral("kind"), QStringLiteral("plateau"));
            marker.insert(QStringLiteral("start_elapsed_ms"), plateauStartSeconds.value(index) * 1000.0);
            double end = plateauEndSeconds.value(index, std::numeric_limits<double>::quiet_NaN());
            if (!std::isfinite(end)) {
                end = latestElapsedSeconds();
            }
            end = std::max(plateauStartSeconds.value(index), end);
            marker.insert(QStringLiteral("end_elapsed_ms"), end * 1000.0);
            markers.append(marker);
        }
        summary.insert(QStringLiteral("current_markers"), markers);
        QJsonArray failures;
        if (status == QStringLiteral("fail")) {
            failures.append(stopReason);
        }
        summary.insert(QStringLiteral("failures"), failures);
        addResultRecordContract(summary, QStringLiteral("limejig-gui-current-trace"));

        QSaveFile summaryFile(summaryPath);
        if (!summaryFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
            return {};
        }
        summaryFile.write(QJsonDocument(summary).toJson(QJsonDocument::Indented));
        if (!summaryFile.commit()) {
            return {};
        }
        if (!syncCommittedFileAndParent(summaryPath)) {
            QFile::remove(summaryPath);
            return {};
        }
        sourceLabel = runName;
        updateSummaryText();
        update();
        return summaryPath;
    }

    bool loadLatestCurrentProfile()
    {
        const QString root = expandUserPath(QStringLiteral("~/limejig-batch-logs"));
        QVector<QFileInfo> candidates;
        QDirIterator iterator(root, QStringList{QStringLiteral("summary.json")},
                              QDir::Files, QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            candidates.append(QFileInfo(iterator.next()));
        }
        std::sort(candidates.begin(), candidates.end(), [](const QFileInfo &left, const QFileInfo &right) {
            return left.lastModified() > right.lastModified();
        });
        for (const QFileInfo &candidate : candidates) {
            if (loadSummary(candidate.absoluteFilePath())) {
                return true;
            }
        }
        clearGraph();
        return false;
    }

    bool loadSummary(const QString &summaryPath)
    {
        QFile summaryFile(expandUserPath(summaryPath));
        if (!summaryFile.open(QIODevice::ReadOnly)) {
            return false;
        }
        const QJsonDocument document = QJsonDocument::fromJson(summaryFile.readAll());
        if (!document.isObject()) {
            return false;
        }
        const QJsonObject object = document.object();
        const QJsonObject facts = object.value(QStringLiteral("facts")).toObject();
        const bool isCurrentProfile = object.value(QStringLiteral("profile_type")).toString() ==
                                          QStringLiteral("dut_5v_current") ||
                                      facts.contains(QStringLiteral("current_avg_ma")) ||
                                      facts.contains(QStringLiteral("profile_stage"));
        if (!isCurrentProfile) {
            return false;
        }

        QVector<double> parsedCurrent;
        QVector<double> parsedBus;
        QVector<double> parsedPower;
        QVector<double> parsedElapsed;
        QVector<bool> parsedFaults;
        QVector<bool> parsedAlerts;
        QVector<bool> parsedCm5Faults;
        QVector<double> parsedPlateauStarts;
        QVector<double> parsedPlateauEnds;
        const QJsonArray samples = object.value(QStringLiteral("current_samples")).toArray();
        for (const QJsonValue &value : samples) {
            if (!value.isObject()) {
                continue;
            }
            const QJsonObject sample = value.toObject();
            bool currentOk = false;
            bool busOk = false;
            bool elapsedOk = false;
            const double current = jsonNumber(sample.value(QStringLiteral("current_ma")), &currentOk);
            const double bus = jsonNumber(sample.value(QStringLiteral("bus_mv")), &busOk);
            const double power = jsonNumber(sample.value(QStringLiteral("power_mw")));
            const double elapsedMs = jsonNumber(sample.value(QStringLiteral("elapsed_ms")), &elapsedOk);
            if (!currentOk) {
                continue;
            }
            parsedCurrent.append(current);
            parsedBus.append(busOk ? bus : std::numeric_limits<double>::quiet_NaN());
            parsedPower.append(power);
            parsedElapsed.append(elapsedOk ? elapsedMs / 1000.0 : static_cast<double>(parsedCurrent.size() - 1));
            parsedFaults.append(sample.value(QStringLiteral("fault")).toInt() != 0);
            parsedAlerts.append(sample.value(QStringLiteral("alert")).toInt() != 0);
            parsedCm5Faults.append(sample.value(QStringLiteral("cm5_usb_fault")).toInt() != 0);
        }

        QString logPath = object.value(QStringLiteral("log_path")).toString();
        if (logPath.isEmpty()) {
            logPath = QFileInfo(summaryFile).dir().filePath(QStringLiteral("current-profile.log"));
        }
        if (parsedCurrent.isEmpty()) {
            loadLogSamples(logPath, facts, parsedCurrent, parsedBus, parsedElapsed, parsedFaults);
            parsedPower.fill(std::numeric_limits<double>::quiet_NaN(), parsedCurrent.size());
            parsedAlerts.fill(false, parsedCurrent.size());
            parsedCm5Faults.fill(false, parsedCurrent.size());
        }
        if (parsedCurrent.isEmpty()) {
            return false;
        }

        const QJsonArray markers = object.value(QStringLiteral("current_markers")).toArray();
        for (const QJsonValue &value : markers) {
            if (!value.isObject()) {
                continue;
            }
            const QJsonObject marker = value.toObject();
            if (marker.value(QStringLiteral("kind")).toString() != QStringLiteral("plateau")) {
                continue;
            }
            bool startOk = false;
            bool endOk = false;
            const double startMs = jsonNumber(marker.value(QStringLiteral("start_elapsed_ms")), &startOk);
            const double endMs = jsonNumber(marker.value(QStringLiteral("end_elapsed_ms")), &endOk);
            if (!startOk) {
                continue;
            }
            parsedPlateauStarts.append(startMs / 1000.0);
            parsedPlateauEnds.append(endOk ? endMs / 1000.0 : parsedElapsed.last());
        }

        currentMa = parsedCurrent;
        busMv = parsedBus;
        powerMw = parsedPower;
        elapsedSeconds = parsedElapsed;
        faultSamples = parsedFaults;
        alertSamples = parsedAlerts;
        cm5FaultSamples = parsedCm5Faults;
        plateauStartSeconds = parsedPlateauStarts;
        plateauEndSeconds = parsedPlateauEnds;
        activePlateauMarker = -1;
        status = object.value(QStringLiteral("status")).toString();
        stage = facts.value(QStringLiteral("profile_stage")).toString();
        dutId = facts.value(QStringLiteral("dut_id")).toString();
        sourceLabel = QFileInfo(summaryFile).dir().dirName();
        live = false;
        displayStartMs = 0;
        averageCurrentMa = jsonNumber(facts.value(QStringLiteral("current_avg_ma")));
        averageBusMv = jsonNumber(facts.value(QStringLiteral("bus_avg_mv")));
        if (!std::isfinite(averageCurrentMa)) {
            averageCurrentMa = finiteAverage(currentMa);
        }
        if (!std::isfinite(averageBusMv)) {
            averageBusMv = finiteAverage(busMv);
        }
        updateSummaryText();
        update();
        return true;
    }

    bool hasData() const
    {
        return !currentMa.isEmpty();
    }

    QString summary() const
    {
        return summaryText;
    }

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && live) {
            resetLiveTrace();
            if (resetCallback) {
                resetCallback();
            }
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.fillRect(rect(), QColor(QStringLiteral("#ffffff")));

        const QRect bounds = rect().adjusted(10, 8, -10, -10);
        painter.setPen(QColor(QStringLiteral("#374151")));
        painter.drawText(QRectF(bounds.left(), bounds.top(), bounds.width(), 36),
                         Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, summaryText);

        const QRect plot = bounds.adjusted(55, 42, -16, -42);
        painter.setPen(QColor(QStringLiteral("#c8cdd5")));
        painter.drawRect(plot);
        if (currentMa.isEmpty()) {
            painter.setPen(QColor(QStringLiteral("#6b7280")));
            painter.drawText(plot, Qt::AlignCenter,
                             live ? label("Waiting for the first live 5V current sample") : emptyText);
            return;
        }

        const double latestElapsed = elapsedSeconds.isEmpty() ? 0.0 : elapsedSeconds.last();
        const double timeSpan = dynamicTimeSpan(latestElapsed);
        const double xMax = latestElapsed <= kMaximumTimelineSeconds ? timeSpan : latestElapsed;
        const double xMin = latestElapsed <= kMaximumTimelineSeconds ? 0.0
                                                                     : latestElapsed - kMaximumTimelineSeconds;
        const int firstVisible = static_cast<int>(
            std::lower_bound(elapsedSeconds.begin(), elapsedSeconds.end(), xMin) - elapsedSeconds.begin());
        const auto visibleBegin = currentMa.begin() + firstVisible;
        const auto limits = std::minmax_element(visibleBegin, currentMa.end());
        const double rawMin = *limits.first;
        const double rawMax = *limits.second;
        const double margin = std::max(2.0, std::max(std::abs(rawMin), std::abs(rawMax)) * 0.02);
        double yMin = std::max(0.0, rawMin - margin);
        double yMax = rawMax + margin;
        if (std::abs(yMax - yMin) < 0.1) {
            yMin = std::max(0.0, yMin - 1.0);
            yMax += 1.0;
        }
        auto xAt = [&](int index) {
            const double value = index < elapsedSeconds.size() ? elapsedSeconds[index] : static_cast<double>(index);
            return plot.left() + (value - xMin) * static_cast<double>(plot.width()) / (xMax - xMin);
        };
        auto yAt = [&](double value) {
            return plot.top() + (yMax - value) * static_cast<double>(plot.height()) / (yMax - yMin);
        };

        for (int markerIndex = 0; markerIndex < plateauStartSeconds.size(); ++markerIndex) {
            const double markerStart = plateauStartSeconds.value(markerIndex);
            double markerEnd = plateauEndSeconds.value(
                markerIndex, std::numeric_limits<double>::quiet_NaN());
            const bool markerActive = markerIndex == activePlateauMarker;
            if (markerActive || !std::isfinite(markerEnd)) {
                markerEnd = latestElapsed;
            }
            if (markerEnd < xMin || markerStart > xMax) {
                continue;
            }
            const double visibleStart = std::clamp(markerStart, xMin, xMax);
            const double visibleEnd = std::clamp(std::max(markerStart, markerEnd), xMin, xMax);
            const double left = plot.left() + (visibleStart - xMin) * plot.width() / (xMax - xMin);
            const double right = plot.left() + (visibleEnd - xMin) * plot.width() / (xMax - xMin);
            QColor markerFill(QStringLiteral("#f59e0b"));
            markerFill.setAlpha(42);
            painter.fillRect(QRectF(left, plot.top(), std::max(2.0, right - left), plot.height()),
                             markerFill);
            painter.setPen(QPen(QColor(QStringLiteral("#b45309")), 1.2, Qt::DashLine));
            painter.drawLine(QPointF(left, plot.top()), QPointF(left, plot.bottom()));
            if (!markerActive && right > left + 1.0) {
                painter.drawLine(QPointF(right, plot.top()), QPointF(right, plot.bottom()));
            }
            const QString markerText = markerActive ? label("PLATEAU ACTIVE") : label("PLATEAU");
            painter.setPen(QColor(QStringLiteral("#92400e")));
            const double labelWidth = 130.0;
            const double labelLeft = std::clamp(left + 4.0,
                                                static_cast<double>(plot.left() + 2),
                                                static_cast<double>(plot.right()) - labelWidth - 2.0);
            painter.drawText(QRectF(labelLeft, plot.top() + 3.0, labelWidth, 18.0),
                             Qt::AlignLeft | Qt::AlignVCenter, markerText);
        }

        for (int tick = 0; tick <= 4; ++tick) {
            const double y = plot.top() + tick * static_cast<double>(plot.height()) / 4.0;
            const double value = yMax - tick * (yMax - yMin) / 4.0;
            painter.setPen(QColor(QStringLiteral("#e5e7eb")));
            painter.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
            painter.setPen(QColor(QStringLiteral("#4b5563")));
            painter.drawText(QRectF(bounds.left(), y - 9, 47, 18),
                             Qt::AlignRight | Qt::AlignVCenter,
                             QStringLiteral("%1").arg(value, 0, 'f', 1));
        }

        for (int tick = 0; tick <= 4; ++tick) {
            const double x = plot.left() + tick * static_cast<double>(plot.width()) / 4.0;
            const double value = xMin + tick * (xMax - xMin) / 4.0;
            painter.setPen(QColor(QStringLiteral("#e5e7eb")));
            painter.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
            painter.setPen(QColor(QStringLiteral("#4b5563")));
            painter.drawText(QRectF(x - 38, plot.bottom() + 2, 76, 18),
                             Qt::AlignCenter, formatElapsed(value));
        }

        double visibleCurrentSum = 0.0;
        int visibleCurrentCount = 0;
        for (int index = firstVisible; index < currentMa.size(); ++index) {
            if (std::isfinite(currentMa[index])) {
                visibleCurrentSum += currentMa[index];
                ++visibleCurrentCount;
            }
        }
        const double visibleAverage = visibleCurrentCount > 0
            ? visibleCurrentSum / visibleCurrentCount
            : std::numeric_limits<double>::quiet_NaN();
        if (std::isfinite(visibleAverage)) {
            painter.setPen(QPen(QColor(QStringLiteral("#2f8a45")), 1.0, Qt::DashLine));
            const double averageY = yAt(visibleAverage);
            painter.drawLine(QPointF(plot.left(), averageY), QPointF(plot.right(), averageY));
        }

        painter.setPen(QPen(QColor(QStringLiteral("#1f77b4")), 2.2));
        QPointF previous;
        bool havePrevious = false;
        for (int index = firstVisible; index < currentMa.size(); ++index) {
            const QPointF point(xAt(index), yAt(currentMa[index]));
            if (havePrevious) {
                painter.drawLine(previous, point);
            }
            previous = point;
            havePrevious = true;
        }
        const int visibleCount = currentMa.size() - firstVisible;
        const int pointStride = std::max(1, visibleCount / 600);
        for (int index = firstVisible; index < currentMa.size(); index += pointStride) {
            const bool fault = (index < faultSamples.size() && faultSamples[index]) ||
                               (index < cm5FaultSamples.size() && cm5FaultSamples[index]);
            painter.setPen(fault ? QColor(QStringLiteral("#a82020")) : QColor(QStringLiteral("#1f77b4")));
            painter.setBrush(fault ? QColor(QStringLiteral("#d62728")) : QColor(QStringLiteral("#1f77b4")));
            painter.drawEllipse(QPointF(xAt(index), yAt(currentMa[index])), fault ? 4.0 : 2.6, fault ? 4.0 : 2.6);
        }

        painter.setBrush(Qt::NoBrush);
        painter.setPen(QColor(QStringLiteral("#4b5563")));
        painter.drawText(QRectF(plot.left(), plot.bottom() + 22, plot.width(), 18),
                         Qt::AlignLeft | Qt::AlignVCenter,
                         label("Current (mA)"));
        painter.drawText(QRectF(plot.left(), plot.bottom() + 22, plot.width(), 18),
                         Qt::AlignCenter,
                         label("timeline %1 / max 30:00").arg(formatElapsed(latestElapsed)));
        painter.drawText(QRectF(plot.left(), plot.bottom() + 22, plot.width(), 18),
                         Qt::AlignRight | Qt::AlignVCenter,
                         live ? label("click to clear history") : sourceLabel);
    }

private:
    static QString label(const char *source)
    {
        return QCoreApplication::translate("MainWindow", source);
    }

    static QString statusLabel(const QString &value)
    {
        if (value == QStringLiteral("pass")) {
            return label("pass");
        }
        if (value == QStringLiteral("fail")) {
            return label("fail");
        }
        if (value == QStringLiteral("live")) {
            return label("LIVE");
        }
        return value.isEmpty() ? label("unknown") : value;
    }

    static QString formatElapsed(double seconds)
    {
        const int rounded = std::max(0, static_cast<int>(std::round(seconds)));
        const int hours = rounded / 3600;
        const int minutes = (rounded % 3600) / 60;
        const int remaining = rounded % 60;
        if (hours > 0) {
            return QStringLiteral("%1:%2:%3")
                .arg(hours).arg(minutes, 2, 10, QLatin1Char('0')).arg(remaining, 2, 10, QLatin1Char('0'));
        }
        return QStringLiteral("%1:%2").arg(minutes).arg(remaining, 2, 10, QLatin1Char('0'));
    }

    static double dynamicTimeSpan(double elapsed)
    {
        constexpr double spans[] = {5.0, 10.0, 15.0, 30.0, 60.0, 120.0,
                                    300.0, 600.0, 900.0, kMaximumTimelineSeconds};
        for (const double span : spans) {
            if (elapsed <= span) {
                return span;
            }
        }
        return kMaximumTimelineSeconds;
    }

    double relativeElapsedSeconds(qint64 nowMs) const
    {
        if (displayStartMs <= 0 || nowMs <= displayStartMs) {
            return 0.0;
        }
        return static_cast<double>(nowMs - displayStartMs) / 1000.0;
    }

    static double jsonNumber(const QJsonValue &value, bool *ok = nullptr)
    {
        bool converted = false;
        double result = std::numeric_limits<double>::quiet_NaN();
        if (value.isDouble()) {
            result = value.toDouble();
            converted = true;
        } else if (value.isString()) {
            result = value.toString().toDouble(&converted);
        }
        if (ok != nullptr) {
            *ok = converted;
        }
        return converted ? result : std::numeric_limits<double>::quiet_NaN();
    }

    static double finiteAverage(const QVector<double> &values)
    {
        double sum = 0.0;
        int count = 0;
        for (const double value : values) {
            if (std::isfinite(value)) {
                sum += value;
                ++count;
            }
        }
        return count > 0 ? sum / count : std::numeric_limits<double>::quiet_NaN();
    }

    static void loadLogSamples(const QString &path, const QJsonObject &facts,
                               QVector<double> &currents, QVector<double> &buses,
                               QVector<double> &elapsed, QVector<bool> &faults)
    {
        QFile file(expandUserPath(path));
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            return;
        }
        bool intervalOk = false;
        const double parsedInterval = jsonNumber(facts.value(QStringLiteral("interval_ms")), &intervalOk);
        const double sampleIntervalMs = intervalOk ? parsedInterval : 100.0;
        QTextStream stream(&file);
        while (!stream.atEnd()) {
            const QString line = stream.readLine();
            const QString sampleText = tokenValue(line, QStringLiteral("sample"));
            const QString currentText = tokenValue(line, QStringLiteral("current_ma"));
            if (sampleText.isEmpty() || currentText.isEmpty()) {
                continue;
            }
            bool indexOk = false;
            bool currentOk = false;
            const int index = sampleText.toInt(&indexOk);
            const double current = currentText.toDouble(&currentOk);
            if (!indexOk || !currentOk) {
                continue;
            }
            bool busOk = false;
            const double bus = tokenValue(line, QStringLiteral("bus_mv")).toDouble(&busOk);
            currents.append(current);
            buses.append(busOk ? bus : std::numeric_limits<double>::quiet_NaN());
            elapsed.append(index * sampleIntervalMs / 1000.0);
            faults.append(tokenValue(line, QStringLiteral("fault")) == QStringLiteral("1") ||
                          tokenValue(line, QStringLiteral("cm5_usb_fault")) == QStringLiteral("1"));
        }
    }

    void updateSummaryText()
    {
        if (currentMa.isEmpty()) {
            summaryText = live
                ? label("%1 / LIVE  waiting for current samples; click graph to reset the timeline")
                      .arg(dutId.isEmpty() ? label("current DUT") : dutId)
                : emptyText;
            return;
        }
        const auto limits = std::minmax_element(currentMa.begin(), currentMa.end());
        const double minimum = *limits.first;
        const double maximum = *limits.second;
        QString stageText = label("unknown stage");
        if (stage == QStringLiteral("empty")) {
            stageText = label("empty board");
        } else if (stage == QStringLiteral("flashed")) {
            stageText = label("flashed board");
        } else if (stage == QStringLiteral("live")) {
            stageText = label("live rail session");
        }
        const QString busText = std::isfinite(averageBusMv)
            ? QStringLiteral("%1 V").arg(averageBusMv / 1000.0, 0, 'f', 3)
            : label("unknown");
        summaryText = label("%1 / %2 / %3  current avg %4 mA  span %5..%6 mA  bus %7")
                          .arg(dutId.isEmpty() ? label("current DUT") : dutId,
                               statusLabel(status), stageText)
                          .arg(averageCurrentMa, 0, 'f', 1)
                          .arg(minimum, 0, 'f', 1)
                          .arg(maximum, 0, 'f', 1)
                          .arg(busText);
        const int faultCount = std::count(faultSamples.begin(), faultSamples.end(), true) +
                               std::count(cm5FaultSamples.begin(), cm5FaultSamples.end(), true);
        if (faultCount > 0) {
            summaryText += QStringLiteral("  ") + label("fault samples %1").arg(faultCount);
        }
        if (activePlateauMarker >= 0) {
            summaryText += QStringLiteral("  ") + label("PLATEAU ACTIVE");
        }
    }

    QVector<double> currentMa;
    QVector<double> busMv;
    QVector<double> powerMw;
    QVector<double> elapsedSeconds;
    QVector<bool> faultSamples;
    QVector<bool> alertSamples;
    QVector<bool> cm5FaultSamples;
    QVector<double> plateauStartSeconds;
    QVector<double> plateauEndSeconds;
    QString emptyText;
    QString summaryText;
    QString status;
    QString stage;
    QString dutId;
    QString sourceLabel;
    bool live = false;
    qint64 displayStartMs = 0;
    QDateTime traceStartedAt;
    int activePlateauMarker = -1;
    std::function<void()> resetCallback;
    double averageCurrentMa = std::numeric_limits<double>::quiet_NaN();
    double averageBusMv = std::numeric_limits<double>::quiet_NaN();
};

class MainWindow final : public QWidget {
public:
    explicit MainWindow(bool kioskMode, const QString &initialLanguage,
                        bool runStartupHardwareCheck = true, QWidget *parent = nullptr)
        : QWidget(parent), kiosk(kioskMode), procedureStates(kProcedureCount, QStringLiteral("pending"))
    {
        installLanguage(initialLanguage, false);
        setMinimumSize(1180, 1020);

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(12, 12, 12, 12);
        root->setSpacing(10);

        auto *header = new QHBoxLayout;
        header->setSpacing(10);
        titleLabel = new QLabel;
        titleLabel->setObjectName("title");
        header->addWidget(titleLabel, 1);

        busyLabel = new QLabel;
        busyLabel->setObjectName("busyBanner");
        busyLabel->setAlignment(Qt::AlignCenter);
        busyLabel->setMinimumWidth(260);
        busyLabel->setMinimumHeight(36);
        busyLabel->setVisible(false);
        header->addWidget(busyLabel);

        languageButton = new QPushButton;
        languageButton->setObjectName("languageToggle");
        languageButton->setMinimumWidth(92);
        languageButton->setMinimumHeight(36);
        header->addWidget(languageButton);
        ft601ClearButton = new QPushButton;
        ft601ClearButton->setObjectName("ft601ClearButton");
        ft601ClearButton->setMinimumWidth(174);
        ft601ClearButton->setMinimumHeight(36);
        header->addWidget(ft601ClearButton);
        qspiClearButton = new QPushButton;
        qspiClearButton->setObjectName("qspiClearButton");
        qspiClearButton->setMinimumWidth(142);
        qspiClearButton->setMinimumHeight(36);
        header->addWidget(qspiClearButton);
        root->addLayout(header);

        auto *content = new QHBoxLayout;
        content->setSpacing(12);
        root->addLayout(content, 1);

        procedureBox = new QGroupBox;
        procedureBox->setMinimumWidth(540);
        procedureBox->setMaximumWidth(680);
        auto *procedureLayout = new QVBoxLayout(procedureBox);
        procedureLayout->setSpacing(4);

        for (int i = 0; i < kProcedureCount; ++i) {
            auto *row = new QWidget;
            auto *rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            rowLayout->setSpacing(8);

            auto *badge = new QLabel(QString::number(i + 1));
            badge->setObjectName("stepBadge");
            badge->setAlignment(Qt::AlignCenter);
            badge->setFixedSize(48, 56);
            rowLayout->addWidget(badge);

            auto *button = new QPushButton;
            button->setObjectName(QStringLiteral("procedureButton%1").arg(i + 1));
            button->setMinimumHeight(56);
            button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            rowLayout->addWidget(button, 1);
            procedureButtons.append(button);

            auto *stateLabel = new QLabel;
            stateLabel->setObjectName("stepState");
            stateLabel->setAlignment(Qt::AlignCenter);
            stateLabel->setFixedSize(102, 56);
            rowLayout->addWidget(stateLabel);
            procedureStateLabels.append(stateLabel);

            connect(button, &QPushButton::clicked, this, [this, i]() {
                runProcedureSafely(i);
            });
            row->setMinimumHeight(56);
            procedureLayout->addWidget(row);
        }

        runAllButton = new QPushButton;
        runAllButton->setObjectName(QStringLiteral("runAllButton"));
        runAllButton->setMinimumHeight(58);
        procedureLayout->addWidget(runAllButton);

        runMissingBox = new QCheckBox;
        runMissingBox->setChecked(true);
        procedureLayout->addWidget(runMissingBox);

        auto *actionRow = new QHBoxLayout;
        actionRow->setSpacing(8);
        dutReplacedButton = new QPushButton;
        clearButton = new QPushButton;
        dutReplacedButton->setMinimumHeight(52);
        clearButton->setMinimumHeight(52);
        actionRow->addWidget(dutReplacedButton);
        actionRow->addWidget(clearButton);
        procedureLayout->addLayout(actionRow);

        content->addWidget(procedureBox);

        rightTabs = new QTabWidget;
        rightTabs->setObjectName(QStringLiteral("rightTabs"));
        content->addWidget(rightTabs, 1);

        graphsTab = new QWidget;
        graphsTab->setObjectName(QStringLiteral("graphsTab"));
        auto *graphsLayout = new QVBoxLayout(graphsTab);
        graphsLayout->setContentsMargins(8, 8, 8, 8);
        graphsLayout->setSpacing(10);

        plateauBox = new QGroupBox;
        auto *plateauLayout = new QVBoxLayout(plateauBox);
        plateauGraph = new PlateauGraphWidget;
        plateauLayout->addWidget(plateauGraph);
        graphsLayout->addWidget(plateauBox, 1);

        currentBox = new QGroupBox;
        auto *currentLayout = new QVBoxLayout(currentBox);
        currentGraph = new CurrentGraphWidget;
        currentLayout->addWidget(currentGraph);
        graphsLayout->addWidget(currentBox, 1);
        rightTabs->addTab(graphsTab, QString());

        dutLogTab = new QWidget;
        dutLogTab->setObjectName(QStringLiteral("dutLogTab"));
        auto *dutLogLayout = new QVBoxLayout(dutLogTab);
        dutLogLayout->setContentsMargins(8, 8, 8, 8);
        dutLogLayout->setSpacing(10);

        dutBox = new QGroupBox;
        dutBox->setObjectName(QStringLiteral("dutBox"));
        auto *dutGrid = new QGridLayout(dutBox);
        dutGrid->setContentsMargins(10, 8, 10, 8);
        dutGrid->setHorizontalSpacing(10);
        dutGrid->setVerticalSpacing(4);
        dutGrid->setColumnStretch(1, 1);
        dutGrid->setColumnStretch(3, 1);
        addDutStatus(dutGrid, 0, hardwareUidValue);
        addDutStatus(dutGrid, 1, identityValue);
        addDutStatus(dutGrid, 2, ft601UsbValue);
        addDutStatus(dutGrid, 3, ft601GateValue);
        addDutStatus(dutGrid, 4, serialValue);
        addDutStatus(dutGrid, 5, jtagGateValue);
        addDutStatus(dutGrid, 6, limeDeviceValue);
        addDutStatus(dutGrid, 7, versionsValue);
        addDutStatus(dutGrid, 8, boardTempValue);
        addDutStatus(dutGrid, 9, lastRunValue);
        addDutStatus(dutGrid, 10, dutPowerValue);
        addDutStatus(dutGrid, 11, dutCurrentValue);
        dutLogLayout->addWidget(dutBox);

        logBox = new QGroupBox;
        auto *logLayout = new QVBoxLayout(logBox);
        log = new QPlainTextEdit;
        log->setObjectName(QStringLiteral("procedureLog"));
        log->setReadOnly(true);
        log->setMaximumBlockCount(2500);
        logLayout->addWidget(log);
        dutLogLayout->addWidget(logBox, 1);
        rightTabs->addTab(dutLogTab, QString());
        rightTabs->setCurrentIndex(0);

        setStyleSheet(QStringLiteral(
            "QWidget { font-size: 16px; }"
            "QLabel#title { font-size: 22px; font-weight: 600; }"
            "QGroupBox { font-weight: 600; }"
            "QLabel#fieldName { color: #374151; font-size: 13px; font-weight: 600; background: transparent; border: none; }"
            "QLabel[role=\"dutValueText\"] { font-size: 14px; background: transparent; border: none; }"
            "QLabel#stepBadge { background: #f3f4f6; border: 1px solid #b8c0cc; border-radius: 3px; font-weight: 600; }"
            "QLabel#stepState { border: 1px solid #b8c0cc; border-radius: 3px; }"
            "QLabel#busyBanner { color: #164c8a; background: #dcecff; border: 1px solid #7aa8d8; border-radius: 3px; font-weight: 600; }"
            "QLabel#stepState[state=\"ok\"] { color: #116b3a; background: #dff5e8; font-weight: 600; }"
            "QLabel#stepState[state=\"warn\"] { color: #7a4b00; background: #fff3c4; font-weight: 600; }"
            "QLabel#stepState[state=\"bad\"] { color: #a82020; background: #ffe2de; font-weight: 600; }"
            "QLabel#stepState[state=\"running\"] { color: #164c8a; background: #dcecff; font-weight: 600; }"
            "QLabel#stepState[state=\"pending\"] { color: #4b5563; background: #f7f7f7; font-weight: 600; }"
            "QLabel[role=\"dutValueText\"][state=\"ok\"] { color: #116b3a; font-weight: 600; }"
            "QLabel[role=\"dutValueText\"][state=\"warn\"] { color: #7a4b00; font-weight: 600; }"
            "QLabel[role=\"dutValueText\"][state=\"bad\"] { color: #a82020; font-weight: 600; }"
            "QLabel[role=\"dutValueText\"][state=\"running\"] { color: #164c8a; font-weight: 600; }"
            "QLabel[role=\"dutValueText\"][state=\"pending\"] { color: #4b5563; font-weight: 600; }"
            "QPushButton { padding: 6px 10px; text-align: left; }"
            "QPushButton#languageToggle { font-size: 13px; text-align: center; }"
            "QPushButton#ft601ClearButton { font-size: 13px; text-align: center; }"
            "QPushButton#qspiClearButton { font-size: 13px; text-align: center; }"
            "QPushButton#runAllButton { font-size: 17px; font-weight: 700; text-align: center; border: 2px solid #4f86bf; border-radius: 4px; }"
            "QPushButton#runAllButton[powerState=\"off\"] { color: #075b2e; background: #c9f4d9; border-color: #2f9d62; }"
            "QPushButton#runAllButton[powerState=\"on\"] { color: #7f1010; background: #ffd2cd; border-color: #d63c31; }"
            "QPushButton#runAllButton[powerState=\"fault\"] { color: white; background: #a82020; border-color: #721010; }"
            "QPushButton#runAllButton[powerState=\"switching\"] { color: #164c8a; background: #dcecff; border-color: #7aa8d8; }"
            "QPushButton#runAllButton[powerState=\"unknown\"] { color: #7a4b00; background: #fff3c4; border-color: #d6a623; }"
            "QTabBar::tab { min-height: 44px; min-width: 180px; padding: 4px 14px; font-weight: 600; }"
            "QPlainTextEdit { font-family: monospace; }"));

        connect(languageButton, &QPushButton::clicked, this, &MainWindow::toggleLanguage);
        connect(ft601ClearButton, &QPushButton::clicked, this, &MainWindow::runFt601FactoryReset);
        connect(qspiClearButton, &QPushButton::clicked, this, &MainWindow::runQspiFactoryErase);
        connect(runAllButton, &QPushButton::clicked, this, [this]() {
            if (procedureQueueActive) {
                requestProcedureQueueStop();
            } else if (dutPowerOn) {
                turnDutPowerOff();
            } else {
                startRunAllSafely();
            }
        });
        connect(dutReplacedButton, &QPushButton::clicked, this, &MainWindow::dutReplaced);
        connect(clearButton, &QPushButton::clicked, log, &QPlainTextEdit::clear);

        currentSampleTimer = new QTimer(this);
        currentSampleTimer->setInterval(kCurrentSampleIntervalMs);
        currentSampleTimer->setTimerType(Qt::PreciseTimer);
        currentSampleWatchdog = new QTimer(this);
        currentSampleWatchdog->setSingleShot(true);
        currentSampleProcess = new QProcess(this);
        currentSampleProcess->setProcessChannelMode(QProcess::SeparateChannels);
        connect(currentSampleTimer, &QTimer::timeout, this, &MainWindow::requestCurrentSample);
        connect(currentSampleWatchdog, &QTimer::timeout, this, [this]() {
            if (!currentSampleRequestPending || currentSampleProcess == nullptr) {
                return;
            }
            currentSampleTimedOut = true;
            currentSampleProcess->kill();
        });
        connect(currentSampleProcess, &QProcess::finished, this,
                [this](int exitCode, QProcess::ExitStatus exitStatus) {
                    handleCurrentSampleFinished(exitCode, exitStatus);
                });
        connect(currentSampleProcess, &QProcess::errorOccurred, this,
                [this](QProcess::ProcessError error) {
                    if (error != QProcess::FailedToStart || !currentSampleRequestPending) {
                        return;
                    }
                    currentSampleRequestPending = false;
                    currentSampleWatchdog->stop();
                    handleCurrentSampleFailure(currentSampleProcess->errorString());
                });

        asyncCommandProcess = new QProcess(this);
        asyncCommandProcess->setProcessChannelMode(QProcess::SeparateChannels);
        asyncCommandTimeout = new QTimer(this);
        asyncCommandTimeout->setSingleShot(true);
        connect(asyncCommandProcess, &QProcess::readyReadStandardOutput,
                this, &MainWindow::collectAsyncCommandOutput);
        connect(asyncCommandProcess, &QProcess::readyReadStandardError,
                this, &MainWindow::collectAsyncCommandOutput);
        connect(asyncCommandProcess, &QProcess::finished, this,
                [this](int exitCode, QProcess::ExitStatus exitStatus) {
                    completeAsyncCommand(exitCode, exitStatus);
                });
        connect(asyncCommandProcess, &QProcess::errorOccurred, this,
                [this](QProcess::ProcessError error) {
                    if (!asyncCommandActive || error != QProcess::FailedToStart) {
                        return;
                    }
                    asyncCommandFailedToStart = true;
                    asyncCommandResult.stderrText += asyncCommandProcess->errorString();
                    completeAsyncCommand(127, QProcess::CrashExit);
                });
        connect(asyncCommandTimeout, &QTimer::timeout, this, [this]() {
            if (!asyncCommandActive || asyncCommandProcess == nullptr) {
                return;
            }
            asyncCommandResult.timeout = true;
            asyncCommandProcess->kill();
        });
        currentGraph->setResetCallback([this]() {
            appendLog(t("Live 5V current graph history cleared; plotting continues."));
        });

        retranslateUi();
        resetDutFields();
        if (plateauGraph != nullptr) {
            plateauGraph->loadLatestBatchGraph();
        }
        if (currentGraph != nullptr) {
            currentGraph->loadLatestCurrentProfile();
        }
        for (int i = 0; i < kProcedureCount; ++i) {
            setProcedureStatus(i, QStringLiteral("pending"));
        }

        if (runStartupHardwareCheck) {
            QTimer::singleShot(100, this, [this]() {
                appendLog(t("startup safe check"));
                forceSafe();
                refreshStatus();
            });
        }
    }

    bool applyPlateauProgressForSelfTest(const QString &line, int expectedRows)
    {
        if (plateauGraph == nullptr) {
            return false;
        }
        if (!plateauGraph->isLivePlateau()) {
            plateauGraph->beginLivePlateau();
        }
        applyPlateauProgressLine(line);
        return plateauGraph->isLivePlateau() &&
               plateauGraph->plateauRowCount() == expectedRows;
    }

    bool applyQspiCurrentProgressForSelfTest(const QString &line, int expectedSamples)
    {
        if (currentGraph == nullptr) {
            return false;
        }
        applyQspiCurrentProgressLine(line);
        return currentGraph->isLive() && currentGraph->sampleCount() == expectedSamples;
    }

    bool validateConsolidatedPowerControlForSelfTest()
    {
        if (runAllButton == nullptr) {
            return false;
        }

        powerSupported = true;
        dutPowerOn = false;
        setPowerBanner(QStringLiteral("off"));
        const bool offStateOk =
            runAllButton->property("powerState").toString() == QStringLiteral("off") &&
            runAllButton->text() == t("ARM + RUN ALL") && runAllButton->isEnabled();

        dutPowerOn = true;
        setPowerBanner(QStringLiteral("on"));
        const bool onStateOk =
            runAllButton->property("powerState").toString() == QStringLiteral("on") &&
            runAllButton->text() == t("TURN DUT 5V OFF") && runAllButton->isEnabled();

        // Leave the simulated fixture in the same confirmed-safe state as real
        // startup and queue closeout, so later UI assertions are deterministic.
        dutPowerOn = false;
        setPowerBanner(QStringLiteral("off"));
        return offStateOk && onStateOk;
    }

    bool runNoDutStep3ForSelfTest()
    {
        // Exercise the same clicked-button path used by the operator without
        // allowing the normal power precondition to mask the USB guard.
        powerSupported = false;
        firstStageBlocked = true;
        runMissingBox->setChecked(false);
        procedureQueueSelfTestNoSideEffects = true;
        procedureButtons[2]->click();
        QEventLoop loop;
        QTimer poll;
        QTimer guard;
        connect(&poll, &QTimer::timeout, this, [this, &loop]() {
            if (!procedureQueueActive) {
                loop.quit();
            }
        });
        connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
        poll.start(10);
        guard.setSingleShot(true);
        guard.start(2000);
        if (procedureQueueActive) {
            loop.exec();
        }
        poll.stop();
        guard.stop();
        procedureQueueSelfTestNoSideEffects = false;
        return firstStageBlocked && procedureStates[2] == QStringLiteral("warn") &&
               !busyActive && !procedureQueueActive;
    }

    bool rejectBusyKioskCloseForSelfTest()
    {
        const bool previousKiosk = kiosk;
        kiosk = true;
        setBusy(true, kProcedureNames[2]);
        QCloseEvent event;
        closeEvent(&event);
        const bool rejected = !event.isAccepted();
        setBusy(false);
        kiosk = previousKiosk;
        return rejected;
    }

    bool runTrueAsyncProcedureForSelfTest()
    {
        QEventLoop loop;
        QTimer heartbeat;
        QTimer guard;
        int heartbeatCount = 0;
        int progressCount = 0;
        bool completed = false;
        bool commandPassed = false;
        connect(&heartbeat, &QTimer::timeout, this, [&heartbeatCount]() {
            ++heartbeatCount;
        });
        connect(&guard, &QTimer::timeout, this, [this, &loop]() {
            if (asyncCommandActive && asyncCommandProcess != nullptr) {
                asyncCommandProcess->kill();
            }
            loop.quit();
        });
        heartbeat.start(20);
        guard.setSingleShot(true);
        guard.start(2000);
        const bool started = startAsyncLogged(
            "async self-test",
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"),
             QStringLiteral("printf 'async-start\\n'; sleep 0.2; printf 'async-finish\\n'")},
            1000,
            true,
            [&progressCount](const QString &stdoutChunk, const QString &) {
                if (!stdoutChunk.isEmpty()) {
                    ++progressCount;
                }
            },
            [&loop, &completed, &commandPassed](const CommandResult &result) {
                completed = true;
                commandPassed = result.exitCode == 0 &&
                    result.stdoutText.contains(QStringLiteral("async-start")) &&
                    result.stdoutText.contains(QStringLiteral("async-finish"));
                loop.quit();
            });
        if (started) {
            loop.exec();
        }
        guard.stop();
        heartbeat.stop();
        return started && completed && commandPassed && heartbeatCount >= 3 &&
            progressCount >= 2 && !busyActive;
    }

    bool runQueuedProcedureForSelfTest()
    {
        if (procedureQueueActive) {
            return false;
        }
        QEventLoop loop;
        QTimer guard;
        bool completed = false;
        bool passed = false;
        procedureQueueSelfTestSteps.clear();
        // A startup/status probe with U9 off legitimately records the DUT USB
        // path as blocked.  Starting again at Step 1 must discard that stale
        // observation and let the powered Step 2 probe establish the current
        // USB state.
        firstStageBlocked = true;
        for (int index = 0; index < kProcedureCount; ++index) {
            setProcedureStatus(index, QStringLiteral("pending"));
        }
        procedureQueueSelfTestFinished = [&loop, &completed, &passed](bool success) {
            completed = true;
            passed = success;
            loop.quit();
        };
        connect(&guard, &QTimer::timeout, this, [this, &loop]() {
            if (procedureQueueActive) {
                finishProcedureQueue(false, QStringLiteral("self-test timeout"));
            }
            loop.quit();
        });
        guard.setSingleShot(true);
        guard.start(3000);
        startProcedureQueue(0, kProcedureCount - 1, ProcedureQueueMode::SelfTest);
        const bool staleFirstStageBlockCleared = !firstStageBlocked;
        loop.exec();
        guard.stop();
        procedureQueueSelfTestFinished = {};

        bool ordered = procedureQueueSelfTestSteps.size() == kProcedureCount;
        for (int index = 0; ordered && index < kProcedureCount; ++index) {
            ordered = procedureQueueSelfTestSteps.at(index) == index &&
                      procedureStates.value(index) == QStringLiteral("ok");
        }
        QTemporaryDir recordRoot;
        const QString recordPath = recordRoot.isValid()
            ? saveProcedureQueueSummary(ProcedureQueueMode::SelfTest,
                                        kProcedureCount - 1, true, false,
                                        QStringLiteral("self-test"), recordRoot.path())
            : QString();
        const QJsonObject record = readJsonObject(recordPath);
        const bool recordOk =
            record.value(QStringLiteral("result_type")).toString() ==
                QStringLiteral("limejig_11_step_procedure") &&
            record.value(QStringLiteral("record_complete")).toBool(false) &&
            record.value(QStringLiteral("steps")).toArray().size() == kProcedureCount &&
            record.value(QStringLiteral("status")).toString() == QStringLiteral("pass");
        return staleFirstStageBlockCleared && completed && passed && ordered &&
               recordOk && !procedureQueueActive;
    }

    bool runSynchronousQueueCancellationForSelfTest()
    {
        if (procedureQueueActive) {
            return false;
        }
        procedureQueueActive = true;
        procedureQueueCancelRequested = false;
        procedureQueueFailureReason.clear();
        procedureQueueMode = ProcedureQueueMode::SelfTest;
        procedureQueueCurrentIndex = 0;
        procedureQueueTargetIndex = 0;
        procedureQueueNextIndex = 0;
        ++procedureQueueGeneration;
        setProcedureStatus(0, QStringLiteral("running"));
        updateControlEnablement();

        QTimer::singleShot(75, this, [this]() { requestProcedureQueueStop(); });
        QElapsedTimer elapsed;
        elapsed.start();
        const CommandResult result = runLogged(
            "synchronous cancellation self-test",
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"), QStringLiteral("sleep 2")},
            3000,
            false);
        const bool interrupted = result.cancelled && result.exitCode == 130 &&
                                 elapsed.elapsed() < 1500 &&
                                 procedureQueueCancelRequested;
        finishProcedureQueue(false, QStringLiteral("self-test cancellation"), true);
        if (!interrupted || procedureQueueActive || busyActive) {
            return false;
        }

        procedureQueueActive = true;
        procedureQueueCancelRequested = false;
        procedureQueueMode = ProcedureQueueMode::SelfTest;
        procedureQueueCurrentIndex = 0;
        procedureQueueTargetIndex = 0;
        ++procedureQueueGeneration;
        QTimer::singleShot(50, this, [this]() { requestProcedureQueueStop(); });
        elapsed.restart();
        const CommandResult persistentResult = runLogged(
            "persistent safe-boundary self-test",
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"), QStringLiteral("sleep 0.2")},
            1000,
            false,
            false,
            {},
            false);
        const bool safeBoundaryCompleted = !persistentResult.cancelled &&
                                           persistentResult.exitCode == 0 &&
                                           elapsed.elapsed() >= 150 &&
                                           procedureQueueCancelRequested;
        finishProcedureQueue(false, QStringLiteral("self-test safe boundary"), true);
        return safeBoundaryCompleted && !procedureQueueActive && !busyActive;
    }

protected:
    void closeEvent(QCloseEvent *event) override
    {
        // runCommand() deliberately services touch and tab events while a
        // synchronous procedure is active.  A stray window-manager close in
        // that nested event loop must not terminate the kiosk mid-procedure.
        if (kiosk && busyActive) {
            appendLog(t("Unexpected close request ignored while a procedure is running."));
            event->ignore();
            return;
        }
        appendLog(t("exit safe check"));
        const bool traceWasActive = suspendLiveCurrentSampling();
        const CommandResult powerOff = runCommand(QStringLiteral("limejig"),
                                                  {QStringLiteral("power-off-dut")}, 5000);
        finalizeCurrentTrace(traceWasActive,
                             powerOff.exitCode == 0 ? QStringLiteral("pass") : QStringLiteral("fail"),
                             QStringLiteral("application_exit"),
                             powerOff.exitCode == 0 ? QStringLiteral("off") : QStringLiteral("unknown"));
        runCommand(QStringLiteral("limejig"), {QStringLiteral("safe")}, 5000);
        event->accept();
    }

private:
    static constexpr int kCurrentSampleIntervalMs = 250;
    static constexpr int kStartupCurrentGateDelayMs = 1400;
    static constexpr int kPostFt601CurrentGateDelayMs = 1600;
    static constexpr int kQspiActivationDelayMs = 6000;
    static constexpr int kCurrentGateSamples = 20;
    static constexpr double kMinimumPoweredBusMv = 4500.0;
    static constexpr double kProvisioningHighCurrentMa = 550.0;
    static constexpr double kPostFt601MaximumMa = 500.0;

    enum class ProcedureQueueMode {
        None,
        Manual,
        RunAll,
        SelfTest,
    };

    struct StoredStatusText {
        QLabel *label = nullptr;
        bool translatable = false;
        QString source;
        QStringList args;
        QString rawText;
        QByteArray state;
    };

    void addDutStatus(QGridLayout *grid, int index, QLabel *&value)
    {
        auto *label = new QLabel;
        label->setObjectName("fieldName");
        label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        label->setMinimumHeight(28);
        dutNameLabels.append(label);

        value = new QLabel;
        value->setObjectName(QStringLiteral("dutValue%1").arg(index));
        value->setProperty("role", "dutValueText");
        value->setMinimumHeight(28);
        value->setWordWrap(true);
        value->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);

        constexpr int columns = 2;
        const int row = index / columns;
        const int group = index % columns;
        const int labelColumn = group * 2;
        grid->addWidget(label, row, labelColumn);
        grid->addWidget(value, row, labelColumn + 1);
    }

    QString t(const char *source) const
    {
        return QCoreApplication::translate("MainWindow", source);
    }

    void installLanguage(const QString &requestedLanguage, bool updateUi = true)
    {
        if (translatorInstalled) {
            qApp->removeTranslator(&translator);
            translatorInstalled = false;
        }

        QString requested = requestedLanguage;
        if (requested == QStringLiteral("en") || requested == QStringLiteral("en_US")) {
            requested.clear();
        }

        if (!requested.isEmpty()) {
            translatorInstalled = translator.load(QStringLiteral("limejig_%1").arg(requested), translationDirectory());
            if (translatorInstalled) {
                qApp->installTranslator(&translator);
                currentLanguage = requested;
            } else {
                currentLanguage.clear();
            }
        } else {
            currentLanguage.clear();
        }

        if (updateUi) {
            retranslateUi();
            if (!requestedLanguage.isEmpty() && !translatorInstalled && log != nullptr) {
                appendLog(t("translation missing: %1").arg(requestedLanguage));
            }
        }
    }

    void toggleLanguage()
    {
        installLanguage(isChineseLanguage(currentLanguage) ? QString() : QStringLiteral("zh_CN"));
    }

    void retranslateUi()
    {
        setWindowTitle(t("LimeSDR Mini V2 Test"));
        if (titleLabel) {
            titleLabel->setText(t("LimeSDR Mini V2 Test"));
        }
        if (languageButton) {
            languageButton->setText(isChineseLanguage(currentLanguage) ? t("English") : t("Chinese"));
        }
        if (ft601ClearButton) {
            ft601ClearButton->setText(t("Reset FT601 Defaults"));
            ft601ClearButton->setToolTip(t("Reset FT601 EEPROM/config to fresh defaults; the next manufacturing step assigns a new serial"));
        }
        if (qspiClearButton) {
            qspiClearButton->setText(t("Erase QSPI"));
            qspiClearButton->setToolTip(t("Erase DUT QSPI using unified guarded RP2040 firmware"));
        }
        if (busyLabel && busyActive) {
            busyLabel->setText(t("Busy: %1").arg(t(busyTitleSource.constData())));
        }
        setPowerBanner(powerBannerState);
        if (procedureBox) {
            procedureBox->setTitle(t("Board Procedure"));
        }
        if (dutBox) {
            dutBox->setTitle(t("Current DUT"));
        }
        if (logBox) {
            logBox->setTitle(t("Procedure Log"));
        }
        if (plateauBox) {
            plateauBox->setTitle(t("Plateau Status"));
        }
        if (currentBox) {
            currentBox->setTitle(t("DUT 5V Current"));
        }
        if (rightTabs && graphsTab && dutLogTab) {
            rightTabs->setTabText(rightTabs->indexOf(graphsTab), t("Graphs"));
            rightTabs->setTabText(rightTabs->indexOf(dutLogTab), t("DUT / Procedure Log"));
        }
        if (plateauGraph) {
            plateauGraph->setEmptyText(t("No plateau data"));
        }
        if (currentGraph) {
            currentGraph->setEmptyText(t("No 5V current profile data"));
            currentGraph->retranslate();
        }
        for (int i = 0; i < procedureButtons.size(); ++i) {
            procedureButtons[i]->setText(t(kProcedureNames[i]));
        }
        for (int i = 0; i < dutNameLabels.size(); ++i) {
            dutNameLabels[i]->setText(t(kDutLabels[i]));
        }
        retranslateDutStatuses();
        if (runMissingBox) {
            runMissingBox->setText(t("Run missing earlier steps"));
        }
        if (dutReplacedButton) {
            dutReplacedButton->setText(t("DUT Replaced"));
        }
        if (clearButton) {
            clearButton->setText(t("Clear Log"));
        }
        for (int i = 0; i < procedureStates.size(); ++i) {
            setProcedureStatus(i, procedureStates[i]);
        }
    }

    QString stateText(const QString &state) const
    {
        if (state == QStringLiteral("ok")) {
            return t("pass");
        }
        if (state == QStringLiteral("warn")) {
            return t("guarded");
        }
        if (state == QStringLiteral("bad")) {
            return t("fail");
        }
        if (state == QStringLiteral("running")) {
            return t("running");
        }
        return t("not run");
    }

    void setStatus(QLabel *label, const QString &text, const char *state)
    {
        rememberStatus(label, false, QString(), {}, text, state);
        applyStatus(label, text, state);
    }

    void setTranslatedStatus(QLabel *label, const char *source, const char *state,
                             const QStringList &args = {})
    {
        rememberStatus(label, true, QString::fromUtf8(source), args, QString(), state);
        applyStatus(label, translatedText(source, args), state);
    }

    void applyStatus(QLabel *label, const QString &text, const char *state)
    {
        label->setText(text);
        label->setProperty("state", state);
        label->style()->unpolish(label);
        label->style()->polish(label);
    }

    QString translatedText(const char *source, const QStringList &args) const
    {
        QString text = t(source);
        for (const QString &arg : args) {
            text = text.arg(arg);
        }
        return text;
    }

    void rememberStatus(QLabel *label, bool translatable, const QString &source,
                        const QStringList &args, const QString &rawText,
                        const char *state)
    {
        for (StoredStatusText &stored : dutStatusTexts) {
            if (stored.label == label) {
                stored.translatable = translatable;
                stored.source = source;
                stored.args = args;
                stored.rawText = rawText;
                stored.state = QByteArray(state);
                return;
            }
        }
        dutStatusTexts.append({label, translatable, source, args, rawText, QByteArray(state)});
    }

    void retranslateDutStatuses()
    {
        for (const StoredStatusText &stored : dutStatusTexts) {
            if (stored.label == nullptr) {
                continue;
            }
            if (stored.translatable) {
                applyStatus(stored.label, translatedText(stored.source.toUtf8().constData(), stored.args), stored.state.constData());
            } else {
                applyStatus(stored.label, stored.rawText, stored.state.constData());
            }
        }
    }

    void setProcedureStatus(int index, const QString &state)
    {
        if (index < 0 || index >= procedureStateLabels.size()) {
            return;
        }
        procedureStates[index] = state;
        auto *label = procedureStateLabels[index];
        label->setText(stateText(state));
        const QByteArray property = state.toLocal8Bit();
        label->setProperty("state", property.constData());
        label->style()->unpolish(label);
        label->style()->polish(label);
    }

    void appendLog(const QString &text)
    {
        const QString stamp = QDateTime::currentDateTime().toString(Qt::ISODate);
        log->appendPlainText(QStringLiteral("[%1] %2").arg(stamp, text));
        log->verticalScrollBar()->setValue(log->verticalScrollBar()->maximum());
    }

    CommandResult runLogged(const char *titleSource, const QString &program,
                            const QStringList &args, int timeoutMs = 12000,
                            bool updateLastRun = true,
                            bool keepCurrentPlotting = false,
                            const CommandProgressCallback &progressCallback = {},
                            bool allowProcedureCancellation = true)
    {
        const QString title = t(titleSource);
        appendLog(QStringLiteral("$ %1 %2").arg(program, args.join(' ')).trimmed());
        const bool previousBusyPlotting = currentSamplingAllowedWhileBusy;
        currentSamplingAllowedWhileBusy = keepCurrentPlotting;
        setBusy(true, titleSource);
        const int commandGeneration = procedureQueueGeneration;
        const CommandCancelCallback cancelCallback =
            [this, commandGeneration, allowProcedureCancellation]() {
            return allowProcedureCancellation && procedureQueueActive &&
                   procedureQueueCancelRequested &&
                   procedureQueueCurrentIndex >= 0 &&
                   commandGeneration == procedureQueueGeneration;
        };
        const CommandResult result = runCommand(program, args, timeoutMs, progressCallback,
                                                cancelCallback);
        setBusy(false);
        currentSamplingAllowedWhileBusy = previousBusyPlotting;
        const QString suffix = result.cancelled ? t(" cancelled")
                                               : (result.timeout ? t(" timeout") : QString());
        appendLog(QStringLiteral("%1: exit %2%3").arg(title).arg(result.exitCode).arg(suffix));
        if (!result.stdoutText.trimmed().isEmpty()) {
            appendLog(result.stdoutText.trimmed());
        }
        if (!result.stderrText.trimmed().isEmpty()) {
            appendLog(result.stderrText.trimmed());
        }
        if (updateLastRun) {
            setTranslatedStatus(lastRunValue, titleSource, "pending");
        }
        return result;
    }

    bool startAsyncLogged(const char *titleSource, const QString &program,
                          const QStringList &args, int timeoutMs,
                          bool keepCurrentPlotting,
                          const CommandProgressCallback &progressCallback,
                          const AsyncCommandFinishedCallback &finishedCallback)
    {
        if (asyncCommandActive || asyncCommandProcess == nullptr ||
            asyncCommandProcess->state() != QProcess::NotRunning) {
            appendLog(t("Another asynchronous procedure is already active."));
            return false;
        }

        asyncCommandActive = true;
        asyncCommandFailedToStart = false;
        asyncCommandResult = CommandResult{};
        asyncCommandTitleSource = QByteArray(titleSource == nullptr ? "" : titleSource);
        asyncCommandProgressCallback = progressCallback;
        asyncCommandFinishedCallback = finishedCallback;
        asyncPreviousBusyPlotting = currentSamplingAllowedWhileBusy;
        currentSamplingAllowedWhileBusy = keepCurrentPlotting;
        appendLog(QStringLiteral("$ %1 %2").arg(program, args.join(' ')).trimmed());
        setBusy(true, titleSource);

        asyncCommandProcess->setProgram(program);
        asyncCommandProcess->setArguments(args);
        asyncCommandProcess->start();
        asyncCommandTimeout->start(timeoutMs);
        return true;
    }

    void collectAsyncCommandOutput()
    {
        if (!asyncCommandActive || asyncCommandProcess == nullptr) {
            return;
        }
        const QString stdoutChunk =
            QString::fromLocal8Bit(asyncCommandProcess->readAllStandardOutput());
        const QString stderrChunk =
            QString::fromLocal8Bit(asyncCommandProcess->readAllStandardError());
        asyncCommandResult.stdoutText += stdoutChunk;
        asyncCommandResult.stderrText += stderrChunk;
        if (asyncCommandProgressCallback &&
            (!stdoutChunk.isEmpty() || !stderrChunk.isEmpty())) {
            asyncCommandProgressCallback(stdoutChunk, stderrChunk);
        }
    }

    void completeAsyncCommand(int exitCode, QProcess::ExitStatus exitStatus)
    {
        if (!asyncCommandActive) {
            return;
        }
        collectAsyncCommandOutput();
        asyncCommandTimeout->stop();
        if (asyncCommandResult.timeout) {
            asyncCommandResult.exitCode = 124;
        } else if (exitStatus == QProcess::NormalExit) {
            asyncCommandResult.exitCode = exitCode;
        } else if (asyncCommandFailedToStart) {
            asyncCommandResult.exitCode = 127;
        } else {
            asyncCommandResult.exitCode = 125;
        }

        const CommandResult result = asyncCommandResult;
        const QByteArray titleSource = asyncCommandTitleSource;
        AsyncCommandFinishedCallback finishedCallback =
            std::move(asyncCommandFinishedCallback);
        asyncCommandProgressCallback = {};
        asyncCommandFinishedCallback = {};
        asyncCommandActive = false;
        currentSamplingAllowedWhileBusy = asyncPreviousBusyPlotting;
        setBusy(false);

        const QString title = t(titleSource.constData());
        const QString timeoutText = result.timeout ? t(" timeout") : QString();
        appendLog(QStringLiteral("%1: exit %2%3")
                      .arg(title)
                      .arg(result.exitCode)
                      .arg(timeoutText));
        if (!result.stdoutText.trimmed().isEmpty()) {
            appendLog(result.stdoutText.trimmed());
        }
        if (!result.stderrText.trimmed().isEmpty()) {
            appendLog(result.stderrText.trimmed());
        }
        if (finishedCallback) {
            finishedCallback(result);
        }
    }

    void updateControlEnablement()
    {
        const bool procedureIdle = !busyActive && !procedureQueueActive;
        for (QPushButton *button : procedureButtons) {
            button->setEnabled(procedureIdle);
        }
        if (runMissingBox) {
            runMissingBox->setEnabled(procedureIdle);
        }
        if (dutReplacedButton) {
            dutReplacedButton->setEnabled(procedureIdle);
        }
        if (clearButton) {
            clearButton->setEnabled(!busyActive && !procedureQueueActive);
        }
        if (languageButton) {
            languageButton->setEnabled(!busyActive);
        }
        if (ft601ClearButton) {
            ft601ClearButton->setEnabled(procedureIdle);
        }
        if (qspiClearButton) {
            qspiClearButton->setEnabled(procedureIdle);
        }
        if (runAllButton) {
            if (procedureQueueActive) {
                runAllButton->setText(t("STOP RUN - POWER OFF"));
                runAllButton->setToolTip(
                    t("Stop at the next safe boundary and remove DUT 5V"));
            } else if (dutPowerOn) {
                runAllButton->setText(t("TURN DUT 5V OFF"));
                runAllButton->setToolTip(t("Turn DUT 5V off before replacing the DUT"));
            } else {
                runAllButton->setText(t("ARM + RUN ALL"));
                runAllButton->setToolTip(t("One click verifies the fixture, arms DUT 5V, runs all eleven steps, records the result, and turns DUT 5V off"));
            }
            runAllButton->setProperty("powerState", powerBannerState);
            runAllButton->style()->unpolish(runAllButton);
            runAllButton->style()->polish(runAllButton);
            // Keep the stop path touchable while a queued command is active.
            runAllButton->setEnabled(
                procedureQueueActive ||
                (!busyActive && powerSupported &&
                 powerBannerState != QStringLiteral("switching")));
        }
    }

    void setBusy(bool busy, const char *titleSource = "")
    {
        busyActive = busy;
        busyTitleSource = QByteArray(titleSource == nullptr ? "" : titleSource);
        if (busyLabel != nullptr) {
            busyLabel->setText(busy ? t("Busy: %1").arg(t(busyTitleSource.constData())) : QString());
            busyLabel->setVisible(busy);
        }

        updateControlEnablement();

        if (busy) {
            QApplication::setOverrideCursor(Qt::WaitCursor);
        } else {
            QApplication::restoreOverrideCursor();
        }
        QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }

    void setPowerBanner(QString state)
    {
        if (state != QStringLiteral("off") && state != QStringLiteral("on") &&
            state != QStringLiteral("fault") && state != QStringLiteral("switching")) {
            state = QStringLiteral("unknown");
        }
        powerBannerState = state;

        if (dutPowerValue != nullptr) {
            if (state == QStringLiteral("on")) {
                setTranslatedStatus(dutPowerValue, "ON - do not remove", "bad");
            } else if (state == QStringLiteral("off")) {
                setTranslatedStatus(dutPowerValue, "OFF - safe to replace", "ok");
            } else if (state == QStringLiteral("fault")) {
                setTranslatedStatus(dutPowerValue, "FAULT - power off", "bad");
            } else {
                setTranslatedStatus(dutPowerValue, "unknown", "warn");
            }
        }
        updateControlEnablement();
    }

    void refreshPowerState()
    {
        const CommandResult status = runCommand(QStringLiteral("limejig"),
                                                {QStringLiteral("power-status")}, 8000);
        const QString combined = status.stdoutText + status.stderrText;
        if (status.exitCode != 0 || tokenValue(combined, QStringLiteral("control_available")) != QStringLiteral("1")) {
            powerSupported = false;
            dutPowerOn = false;
            setPowerBanner(QStringLiteral("unknown"));
            finishLiveCurrentTrace(QStringLiteral("fail"), QStringLiteral("control_unavailable"),
                                   QStringLiteral("unknown"));
            if (dutCurrentValue != nullptr) {
                setTranslatedStatus(dutCurrentValue, "telemetry unavailable", "warn");
            }
            return;
        }

        powerSupported = true;
        const bool fault = tokenValue(combined, QStringLiteral("fault")) == QStringLiteral("1") ||
                           tokenValue(combined, QStringLiteral("cm5_usb_fault")) == QStringLiteral("1");
        dutPowerOn = tokenValue(combined, QStringLiteral("power")) == QStringLiteral("on");
        if (fault) {
            dutPowerOn = false;
            setPowerBanner(QStringLiteral("fault"));
            finishLiveCurrentTrace(QStringLiteral("fail"), QStringLiteral("power_fault"),
                                   QStringLiteral("off"));
        } else {
            setPowerBanner(dutPowerOn ? QStringLiteral("on") : QStringLiteral("off"));
        }

        if (!dutPowerOn) {
            if (!fault) {
                finishLiveCurrentTrace(QStringLiteral("pass"), QStringLiteral("power_removed"),
                                       QStringLiteral("off"));
            }
            if (dutCurrentValue != nullptr) {
                setTranslatedStatus(dutCurrentValue, "not sampled", "pending");
            }
            return;
        }

        if (!currentTraceActive) {
            startLiveCurrentTrace(cleanupDutId());
        } else {
            requestCurrentSample();
        }
    }

    void startLiveCurrentTrace(const QString &dutId)
    {
        if (currentGraph == nullptr || currentSampleTimer == nullptr || currentSampleProcess == nullptr) {
            return;
        }
        if (currentTraceActive) {
            return;
        }
        currentTraceActive = true;
        currentSampleConsecutiveErrors = 0;
        currentLastSequence = 0;
        currentDroppedSeen = 0;
        currentGraph->beginLiveTrace(dutId, QDateTime::currentMSecsSinceEpoch());
        currentSampleTimer->start();
        setTranslatedStatus(dutCurrentValue, "sampling live", "running");
        appendLog(t("DUT 5V is on; live INA236 current plotting started."));
        requestCurrentSample();
    }

    void resumeLiveCurrentSampling()
    {
        if (currentGraph == nullptr || !currentGraph->isLive() || !dutPowerOn) {
            return;
        }
        currentTraceActive = true;
        currentSampleConsecutiveErrors = 0;
        currentSampleTimer->start();
        requestCurrentSample();
    }

    bool suspendLiveCurrentSampling()
    {
        const bool wasActive = currentTraceActive ||
                               (currentGraph != nullptr && currentGraph->isLive());
        currentTraceActive = false;
        if (currentSampleTimer != nullptr) {
            currentSampleTimer->stop();
        }
        if (currentSampleWatchdog != nullptr) {
            currentSampleWatchdog->stop();
        }
        currentSampleRequestPending = false;
        if (currentSampleProcess != nullptr && currentSampleProcess->state() != QProcess::NotRunning) {
            currentSampleProcess->kill();
            currentSampleProcess->waitForFinished(500);
            currentSampleProcess->readAllStandardOutput();
            currentSampleProcess->readAllStandardError();
        }
        return wasActive;
    }

    void finalizeCurrentTrace(bool traceWasActive, const QString &finalStatus,
                              const QString &stopReason, const QString &finalPower)
    {
        if (!traceWasActive || currentGraph == nullptr) {
            return;
        }
        currentGraph->endLiveTrace(finalStatus);
        const QString summaryPath = currentGraph->saveLiveTrace(
            QStringLiteral("~/limejig-batch-logs"), stopReason, finalPower,
            kCurrentSampleIntervalMs);
        if (summaryPath.isEmpty()) {
            appendLog(t("Live 5V current plotting stopped with no samples to save."));
        } else {
            appendLog(t("Live 5V current trace saved to %1").arg(summaryPath));
        }
    }

    void finishLiveCurrentTrace(const QString &finalStatus, const QString &stopReason,
                                const QString &finalPower)
    {
        const bool traceWasActive = suspendLiveCurrentSampling();
        finalizeCurrentTrace(traceWasActive, finalStatus, stopReason, finalPower);
    }

    void requestCurrentSample()
    {
        if (!currentTraceActive || !dutPowerOn ||
            (busyActive && !currentSamplingAllowedWhileBusy) || currentSampleProcess == nullptr ||
            currentSampleRequestPending || currentSampleProcess->state() != QProcess::NotRunning) {
            return;
        }
        currentSampleTimedOut = false;
        currentSampleRequestPending = true;
        currentSampleProcess->setProgram(QStringLiteral("limejig"));
        currentSampleProcess->setArguments(
            {QStringLiteral("ina-drain"), QStringLiteral("--samples"), QStringLiteral("48")});
        currentSampleProcess->start();
        currentSampleWatchdog->start(3000);
    }

    void handleCurrentSampleFinished(int exitCode, QProcess::ExitStatus exitStatus)
    {
        if (!currentSampleRequestPending || currentSampleProcess == nullptr) {
            return;
        }
        currentSampleRequestPending = false;
        currentSampleWatchdog->stop();
        const QString output = QString::fromLocal8Bit(currentSampleProcess->readAllStandardOutput()) +
                               QString::fromLocal8Bit(currentSampleProcess->readAllStandardError());
        if (!currentTraceActive) {
            return;
        }
        if (exitCode == 75 && output.contains(QStringLiteral("fixture_usb_busy=1"))) {
            return;
        }
        if (currentSampleTimedOut || exitStatus != QProcess::NormalExit || exitCode != 0) {
            handleCurrentSampleFailure(currentSampleTimedOut ? t("INA236 sample timeout")
                                                              : compactLine(output));
            return;
        }

        const QString powerState = tokenValue(output, QStringLiteral("power"));
        if (powerState == QStringLiteral("off")) {
            dutPowerOn = false;
            setPowerBanner(QStringLiteral("off"));
            setTranslatedStatus(dutCurrentValue, "not sampled", "pending");
            appendLog(t("DUT 5V removal detected; live current plotting stopped."));
            finishLiveCurrentTrace(QStringLiteral("pass"), QStringLiteral("power_removed"),
                                   QStringLiteral("off"));
            abortActiveProcedureForPowerFailure(QStringLiteral("DUT 5V was removed unexpectedly"));
            return;
        }

        currentSampleConsecutiveErrors = 0;
        if (powerState != QStringLiteral("on")) {
            handleCurrentSampleFailure(compactLine(output));
            return;
        }

        const qint64 receivedAtMs = QDateTime::currentMSecsSinceEpoch();
        int appended = 0;
        double latestCurrent = 0.0;
        double latestBus = 0.0;
        bool latestAlert = false;
        bool fault = tokenValue(output, QStringLiteral("fault")) == QStringLiteral("1");
        bool cm5Fault = tokenValue(output, QStringLiteral("cm5_usb_fault")) == QStringLiteral("1");
        const QStringList lines = output.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        for (const QString &rawLine : lines) {
            const QString line = rawLine.trimmed();
            if (!line.startsWith(QStringLiteral("sample=")) ||
                tokenValue(line, QStringLiteral("ina")) != QStringLiteral("ok")) {
                continue;
            }
            bool sequenceOk = false;
            bool ageOk = false;
            bool currentOk = false;
            bool busOk = false;
            bool powerOk = false;
            const quint64 sequence = tokenValue(line, QStringLiteral("sequence")).toULongLong(&sequenceOk);
            const qint64 ageMs = tokenValue(line, QStringLiteral("age_ms")).toLongLong(&ageOk);
            const double current = tokenValue(line, QStringLiteral("current_ma")).toDouble(&currentOk);
            const double bus = tokenValue(line, QStringLiteral("bus_mv")).toDouble(&busOk);
            const double power = tokenValue(line, QStringLiteral("power_mw")).toDouble(&powerOk);
            if (!currentOk || !busOk || !powerOk ||
                (sequenceOk && sequence <= currentLastSequence)) {
                continue;
            }
            const bool sampleFault = tokenValue(line, QStringLiteral("fault")) == QStringLiteral("1");
            const bool sampleAlert = tokenValue(line, QStringLiteral("alert")) == QStringLiteral("1");
            const bool sampleCm5Fault =
                tokenValue(line, QStringLiteral("cm5_usb_fault")) == QStringLiteral("1");
            const qint64 sampleTimeMs = ageOk && ageMs >= 0
                ? receivedAtMs - std::min<qint64>(ageMs, 10 * 60 * 1000)
                : receivedAtMs;
            currentGraph->appendLiveSample(sampleTimeMs, current, bus, power,
                                           sampleFault, sampleAlert, sampleCm5Fault);
            if (sequenceOk) {
                currentLastSequence = sequence;
            }
            latestCurrent = current;
            latestBus = bus;
            latestAlert = sampleAlert;
            fault = fault || sampleFault;
            cm5Fault = cm5Fault || sampleCm5Fault;
            ++appended;
        }

        bool droppedOk = false;
        const quint64 dropped = tokenValue(output, QStringLiteral("dropped")).toULongLong(&droppedOk);
        if (droppedOk && dropped > currentDroppedSeen) {
            appendLog(t("RP2040 current buffer overflowed; %1 oldest samples were dropped.")
                          .arg(dropped));
            currentDroppedSeen = dropped;
        }
        if (appended > 0) {
            setStatus(dutCurrentValue,
                      QStringLiteral("%1 mA @ %2 V").arg(latestCurrent, 0, 'f', 1).arg(
                          latestBus / 1000.0, 0, 'f', 3),
                      (fault || cm5Fault) ? "bad" : (latestAlert ? "warn" : "ok"));
        }
        if (fault || cm5Fault) {
            appendLog(t("Power fault detected during live current plotting; forcing DUT 5V off."));
            const bool traceWasActive = suspendLiveCurrentSampling();
            const CommandResult off = runCommand(QStringLiteral("limejig"),
                                                 {QStringLiteral("power-off-dut")}, 8000);
            dutPowerOn = false;
            setPowerBanner(QStringLiteral("fault"));
            finalizeCurrentTrace(traceWasActive, QStringLiteral("fail"),
                                 QStringLiteral("power_fault"),
                                 off.exitCode == 0 ? QStringLiteral("off") : QStringLiteral("unknown"));
            abortActiveProcedureForPowerFailure(QStringLiteral("live current power fault"));
        }
    }

    void handleCurrentSampleFailure(const QString &detail)
    {
        if (!currentTraceActive) {
            return;
        }
        ++currentSampleConsecutiveErrors;
        setTranslatedStatus(dutCurrentValue, "telemetry retry %1 of 3", "warn",
                            {QString::number(currentSampleConsecutiveErrors)});
        if (currentSampleConsecutiveErrors < 3) {
            return;
        }
        appendLog(t("INA236 live sampling failed three times (%1); forcing DUT 5V off.")
                      .arg(detail.isEmpty() ? t("no telemetry") : detail));
        const bool traceWasActive = suspendLiveCurrentSampling();
        const CommandResult off = runCommand(QStringLiteral("limejig"),
                                             {QStringLiteral("power-off-dut")}, 8000);
        dutPowerOn = false;
        setPowerBanner(QStringLiteral("fault"));
        setTranslatedStatus(dutCurrentValue, "telemetry error", "bad");
        finalizeCurrentTrace(traceWasActive, QStringLiteral("fail"),
                             QStringLiteral("telemetry_error"),
                             off.exitCode == 0 ? QStringLiteral("off") : QStringLiteral("unknown"));
        abortActiveProcedureForPowerFailure(QStringLiteral("INA236 telemetry failed three times"));
    }

    void abortActiveProcedureForPowerFailure(const QString &reason)
    {
        if (!procedureQueueActive) {
            return;
        }
        procedureQueueFailureReason = reason;
        if (procedureQueueCurrentIndex >= 0) {
            setProcedureStatus(procedureQueueCurrentIndex, QStringLiteral("bad"));
        }
        if (asyncCommandActive && asyncCommandProcess != nullptr &&
            asyncCommandProcess->state() != QProcess::NotRunning) {
            asyncCommandProcess->kill();
            return;
        }
        // A live-sampling fault can arrive inside runLogged()'s nested event
        // loop. The fault path has already removed U9 power; let the owning
        // command unwind before queue closeout so a persistent writer is not
        // re-entered or killed mid-transaction.
        if (busyActive) {
            return;
        }
        finishProcedureQueue(false, reason);
    }

    void updateCurrentProfile(const QString &text)
    {
        const QString currentMa = tokenValue(text, QStringLiteral("current_avg_ma"));
        const QString busMv = tokenValue(text, QStringLiteral("bus_avg_mv"));
        if (!currentMa.isEmpty()) {
            bool busOk = false;
            const double busV = busMv.toDouble(&busOk) / 1000.0;
            setStatus(dutCurrentValue,
                      busOk ? QStringLiteral("avg %1 mA @ %2 V").arg(currentMa).arg(busV, 0, 'f', 3)
                            : QStringLiteral("avg %1 mA").arg(currentMa),
                      "ok");
        }

        const QString stage = tokenValue(text, QStringLiteral("profile_stage"));
        if (stage == QStringLiteral("empty")) {
            setTranslatedStatus(hardwareUidValue, "empty board current profile", "warn");
        } else if (stage == QStringLiteral("flashed")) {
            setTranslatedStatus(hardwareUidValue, "flashed board current profile", "ok");
        }
    }

    void armDutPower()
    {
        if (!powerSupported) {
            refreshPowerState();
        }
        if (!powerSupported) {
            appendLog(t("DUT 5V control is unavailable; ARM is blocked."));
            setPowerBanner(QStringLiteral("unknown"));
            return;
        }

        if (dutPowerOn) {
            if (!currentTraceActive) {
                startLiveCurrentTrace(cleanupDutId());
            }
            return;
        }

        appendLog(t("Arming DUT 5V; live INA236 plotting will continue until 5V is removed."));
        setPowerBanner(QStringLiteral("switching"));
        const CommandResult result = runLogged(
            "ARM DUT 5V",
            QStringLiteral("limejig"),
            {QStringLiteral("power-on-dut"), QStringLiteral("--i-accept-dut-power-on")},
            8000,
            false);
        const QString combined = result.stdoutText + result.stderrText;
        if (result.exitCode == 0 && tokenValue(combined, QStringLiteral("power")) == QStringLiteral("on") &&
            tokenValue(combined, QStringLiteral("fault")) != QStringLiteral("1")) {
            dutPowerOn = true;
            setPowerBanner(QStringLiteral("on"));
            startLiveCurrentTrace(cleanupDutId());
            setTranslatedStatus(lastRunValue, "DUT 5V armed; current plotting live", "ok");
            setProcedureStatus(0, QStringLiteral("ok"));
            return;
        }

        runCommand(QStringLiteral("limejig"), {QStringLiteral("power-off-dut")}, 8000);
        dutPowerOn = false;
        setPowerBanner(powerSupported ? QStringLiteral("fault") : QStringLiteral("unknown"));
        setTranslatedStatus(dutCurrentValue, "telemetry unavailable", "bad");
        setTranslatedStatus(lastRunValue, "DUT 5V ARM failed", "bad");
    }

    bool turnDutPowerOff(const QString &traceStatus = QStringLiteral("pass"),
                         const QString &stopReason = QStringLiteral("operator_power_off"))
    {
        if (!powerSupported) {
            refreshPowerState();
        }
        if (!powerSupported) {
            setPowerBanner(QStringLiteral("unknown"));
            return false;
        }

        const bool traceWasActive = suspendLiveCurrentSampling();
        setPowerBanner(QStringLiteral("switching"));
        const CommandResult result = runLogged("DUT 5V off", QStringLiteral("limejig"),
                                               {QStringLiteral("power-off-dut")}, 8000, false);
        const QString combined = result.stdoutText + result.stderrText;
        if (result.exitCode == 0 && tokenValue(combined, QStringLiteral("power")) == QStringLiteral("off")) {
            dutPowerOn = false;
            setPowerBanner(QStringLiteral("off"));
            setTranslatedStatus(dutCurrentValue, "not sampled", "pending");
            finalizeCurrentTrace(traceWasActive, traceStatus, stopReason, QStringLiteral("off"));
            return true;
        } else {
            setPowerBanner(QStringLiteral("fault"));
            finalizeCurrentTrace(traceWasActive, QStringLiteral("fail"),
                                 QStringLiteral("power_off_failed"), QStringLiteral("unknown"));
            return false;
        }
    }

    void resetDutFields()
    {
        firstStageBlocked = false;
        setTranslatedStatus(hardwareUidValue, "state pending", "pending");
        setTranslatedStatus(identityValue, "unchecked", "warn");
        setTranslatedStatus(ft601UsbValue, "unknown", "warn");
        setTranslatedStatus(ft601GateValue, "unchecked", "warn");
        setTranslatedStatus(serialValue, "unknown", "warn");
        setTranslatedStatus(jtagGateValue, "unchecked", "warn");
        setTranslatedStatus(limeDeviceValue, "unchecked", "warn");
        setTranslatedStatus(versionsValue, "unchecked", "warn");
        setTranslatedStatus(boardTempValue, "unchecked", "warn");
        setTranslatedStatus(lastRunValue, "none", "pending");
        setPowerBanner(powerBannerState);
        if (dutCurrentValue != nullptr) {
            setTranslatedStatus(dutCurrentValue, "not sampled", "pending");
        }
    }

    bool looksLikeNoDut(const QString &text) const
    {
        return text.contains(QStringLiteral("empty_board_first_stage_required")) ||
               text.contains(QStringLiteral("No available device"), Qt::CaseInsensitive) ||
               text.contains(QStringLiteral("No devices found"), Qt::CaseInsensitive);
    }

    bool ft601UsbAbsent() const
    {
        const CommandResult result = runCommand(QStringLiteral("lsusb"), {}, 5000);
        if (result.exitCode != 0) {
            return false;
        }
        return !result.stdoutText.contains(QStringLiteral("0403:601f"), Qt::CaseInsensitive);
    }

    void markEmptyBoardGate(int procedureIndex)
    {
        firstStageBlocked = true;
        appendLog(t("DUT FT601 USB 0403:601f is absent. Check the DUT USB cable, seating, and power; a stock FT601 also enumerates as 0403:601f."));
        setTranslatedStatus(hardwareUidValue, "DUT USB path absent", "warn");
        setTranslatedStatus(ft601UsbValue, "FT601 absent", "warn");
        setTranslatedStatus(serialValue, "unknown", "warn");
        setTranslatedStatus(ft601GateValue, "check DUT USB cable / seating / power", "warn");
        setTranslatedStatus(jtagGateValue, "USB path required before recovery", "warn");
        setTranslatedStatus(limeDeviceValue, "not available", "warn");
        setTranslatedStatus(lastRunValue, "DUT USB path guarded", "warn");
        if (procedureIndex >= 0) {
            setProcedureStatus(procedureIndex, QStringLiteral("warn"));
        }
    }

    bool blockFt601DependentStep(int procedureIndex)
    {
        const bool usbAbsent = ft601UsbAbsent();
        if (usbAbsent) {
            markEmptyBoardGate(procedureIndex);
            return true;
        }
        if (firstStageBlocked) {
            firstStageBlocked = false;
            setTranslatedStatus(ft601UsbValue, "FT601 present", "ok");
            setTranslatedStatus(hardwareUidValue, "partial/retest pending", "warn");
        }
        return false;
    }

    void recordUnexpectedProcedureFailure(int targetIndex, const QString &detail)
    {
        currentSamplingAllowedWhileBusy = false;
        if (busyActive) {
            setBusy(false);
        }
        setProcedureStatus(targetIndex, QStringLiteral("bad"));
        setTranslatedStatus(lastRunValue, "procedure stopped safely", "bad");
        appendLog(t("Procedure %1 stopped safely after an unexpected error.").arg(targetIndex + 1));
        if (!detail.trimmed().isEmpty()) {
            appendLog(detail.trimmed());
        }
        if (procedureQueueActive) {
            finishProcedureQueue(false, QStringLiteral("unexpected procedure error"));
        } else if (powerSupported && dutPowerOn) {
            turnDutPowerOff(QStringLiteral("fail"), QStringLiteral("unexpected_procedure_error"));
        }
    }

    void runProcedureSafely(int targetIndex)
    {
        try {
            runProcedure(targetIndex);
        } catch (const std::exception &error) {
            recordUnexpectedProcedureFailure(targetIndex, QString::fromLocal8Bit(error.what()));
        } catch (...) {
            recordUnexpectedProcedureFailure(targetIndex, {});
        }
    }

    void startRunAllSafely()
    {
        try {
            if (!powerSupported) {
                refreshPowerState();
            }
            if (!powerSupported) {
                appendLog(t("DUT 5V control is unavailable; Run All is blocked."));
                return;
            }
            resetDutFields();
            for (int index = 0; index < kProcedureCount; ++index) {
                setProcedureStatus(index, QStringLiteral("pending"));
            }
            startupHighCurrentState = false;
            currentFt601Profile = Ft601UsbProfile::Unknown;
            startProcedureQueue(0, kProcedureCount - 1, ProcedureQueueMode::RunAll);
        } catch (const std::exception &error) {
            recordUnexpectedProcedureFailure(0, QString::fromLocal8Bit(error.what()));
        } catch (...) {
            recordUnexpectedProcedureFailure(0, {});
        }
    }

    void runProcedure(int targetIndex)
    {
        if (procedureQueueActive) {
            appendLog(t("A procedure queue is already active."));
            return;
        }

        int firstIndex = targetIndex;
        if (runMissingBox->isChecked()) {
            firstIndex = 0;
            while (firstIndex < targetIndex &&
                   procedureStates.value(firstIndex) == QStringLiteral("ok")) {
                ++firstIndex;
            }
        }
        if (firstIndex > 0 && powerSupported && !dutPowerOn) {
            appendLog(t("DUT 5V is OFF. Enable Run missing earlier steps, run Step 1, or press ARM + RUN ALL."));
            setPowerBanner(QStringLiteral("off"));
            return;
        }
        startProcedureQueue(firstIndex, targetIndex, ProcedureQueueMode::Manual);
    }

    void startProcedureQueue(int firstIndex, int targetIndex, ProcedureQueueMode mode)
    {
        if (procedureQueueActive || firstIndex < 0 || targetIndex < firstIndex ||
            targetIndex >= kProcedureCount) {
            return;
        }
        // firstStageBlocked can be a correct but stale consequence of checking
        // FT601 while U9 is off (startup, factory clear, or a prior DUT).  A
        // queue beginning at the power gate deliberately re-establishes the
        // fixture state; Step 2 will assert the block again if FT601 is still
        // absent after power is applied.
        if (firstIndex == 0) {
            firstStageBlocked = false;
        }
        procedureQueueActive = true;
        procedureQueueCancelRequested = false;
        procedureQueueFailureReason.clear();
        procedureQueueMode = mode;
        procedureQueueNextIndex = firstIndex;
        procedureQueueTargetIndex = targetIndex;
        procedureQueueCurrentIndex = -1;
        procedureQueueTimerPending = false;
        procedureQueueRunId = QDateTime::currentDateTime().toString(
            QStringLiteral("yyyyMMdd-HHmmss-zzz"));
        procedureQueueStartedAt = QDateTime::currentDateTime();
        ++procedureQueueGeneration;
        appendLog(mode == ProcedureQueueMode::RunAll
                      ? t("ARM + RUN ALL started; the fixture owns DUT 5V until safe closeout.")
                      : t("Queued procedure started through Step %1.").arg(targetIndex + 1));
        updateControlEnablement();
        QTimer::singleShot(0, this, [this]() { advanceProcedureQueue(); });
    }

    void requestProcedureQueueStop()
    {
        if (!procedureQueueActive) {
            return;
        }
        procedureQueueCancelRequested = true;
        appendLog(t("Procedure stop requested; the current command will stop at its next safe boundary, then DUT 5V will be removed."));
        if (asyncCommandActive && asyncCommandProcess != nullptr &&
            asyncCommandProcess->state() != QProcess::NotRunning) {
            asyncCommandProcess->kill();
            return;
        }
        // A synchronous runLogged() command services this click through its
        // nested event loop and observes procedureQueueCancelRequested itself.
        // Let that command terminate before normal queue closeout executes.
        if (busyActive) {
            return;
        }
        if (procedureQueueTimerPending) {
            finishProcedureQueue(false, QStringLiteral("operator cancelled"), true);
            return;
        }
        QTimer::singleShot(0, this, [this]() { advanceProcedureQueue(); });
    }

    bool procedureStateAllowsContinuation(int index, const QString &state) const
    {
        if (firstStageBlocked) {
            return false;
        }
        if (state == QStringLiteral("ok")) {
            return true;
        }
        // Plateau may deliberately finish amber for the accepted HW7 BOM,
        // TX2/LNAW edge, or single-outlier policies. Final acceptance can also
        // retain those warnings without turning them into a DUT failure.
        return state == QStringLiteral("warn") && (index == 9 || index == 10);
    }

    void advanceProcedureQueue()
    {
        if (!procedureQueueActive || asyncCommandActive || procedureQueueTimerPending) {
            return;
        }
        if (procedureQueueCancelRequested) {
            finishProcedureQueue(false, QStringLiteral("operator cancelled"), true);
            return;
        }
        while (procedureQueueNextIndex < procedureQueueTargetIndex &&
               procedureStates.value(procedureQueueNextIndex) == QStringLiteral("ok")) {
            ++procedureQueueNextIndex;
        }
        if (procedureQueueNextIndex > procedureQueueTargetIndex) {
            finishProcedureQueue(true, QStringLiteral("all requested steps completed"));
            return;
        }

        procedureQueueCurrentIndex = procedureQueueNextIndex;
        executeProcedure(procedureQueueCurrentIndex);
        if (asyncCommandActive || procedureQueueTimerPending) {
            return;
        }
        procedureStepSettled(procedureQueueCurrentIndex);
    }

    void procedureStepSettled(int index)
    {
        if (!procedureQueueActive || index != procedureQueueCurrentIndex) {
            return;
        }
        procedureQueueTimerPending = false;
        if (!procedureQueueFailureReason.isEmpty()) {
            finishProcedureQueue(false, procedureQueueFailureReason);
            return;
        }
        if (procedureQueueCancelRequested) {
            finishProcedureQueue(false, QStringLiteral("operator cancelled"), true);
            return;
        }
        const QString state = procedureStates.value(index);
        if (!procedureStateAllowsContinuation(index, state)) {
            finishProcedureQueue(false,
                                 QStringLiteral("Step %1 ended in state %2").arg(index + 1).arg(state));
            return;
        }
        if (state == QStringLiteral("warn")) {
            appendLog(t("Step %1 completed with an accepted warning; the queue will continue.")
                          .arg(index + 1));
        }
        procedureQueueNextIndex = index + 1;
        procedureQueueCurrentIndex = -1;
        QTimer::singleShot(0, this, [this]() { advanceProcedureQueue(); });
    }

    void finishProcedureQueue(bool success, const QString &reason, bool cancelled = false)
    {
        if (!procedureQueueActive) {
            return;
        }
        const ProcedureQueueMode finishedMode = procedureQueueMode;
        const int finishedTarget = procedureQueueTargetIndex;
        const bool suppressSideEffects = procedureQueueSelfTestNoSideEffects;
        ++procedureQueueGeneration;
        procedureQueueTimerPending = false;
        // Closeout commands must not inherit the operator-cancel predicate
        // that interrupted the active procedure command.
        procedureQueueCurrentIndex = -1;

        const bool shouldPowerOff = finishedMode == ProcedureQueueMode::RunAll ||
                                    finishedTarget == kProcedureCount - 1 || !success || cancelled;
        bool closeoutFailed = false;
        QString finalReason = reason;
        if (finishedMode != ProcedureQueueMode::SelfTest && !suppressSideEffects &&
            shouldPowerOff) {
            closeoutFailed = !turnDutPowerOff(
                success ? QStringLiteral("pass") : QStringLiteral("fail"),
                cancelled ? QStringLiteral("run_all_cancelled")
                          : (success ? QStringLiteral("run_all_completed")
                                     : QStringLiteral("run_all_failed")));
            if (closeoutFailed) {
                success = false;
                finalReason = QStringLiteral("DUT 5V closeout could not confirm OFF: %1")
                                  .arg(reason);
            }
        }

        QString procedureSummaryPath;
        if (finishedMode != ProcedureQueueMode::SelfTest && !suppressSideEffects) {
            procedureSummaryPath = saveProcedureQueueSummary(
                finishedMode, finishedTarget, success,
                cancelled && !closeoutFailed, finalReason);
        }

        procedureQueueActive = false;
        procedureQueueCancelRequested = false;
        procedureQueueFailureReason.clear();
        procedureQueueMode = ProcedureQueueMode::None;
        procedureQueueCurrentIndex = -1;
        procedureQueueNextIndex = 0;
        procedureQueueTargetIndex = -1;
        updateControlEnablement();

        if (finishedMode == ProcedureQueueMode::SelfTest) {
            if (procedureQueueSelfTestFinished) {
                procedureQueueSelfTestFinished(success);
            }
            return;
        }
        if (!suppressSideEffects) {
            if (!procedureSummaryPath.isEmpty()) {
                appendLog(t("Procedure summary saved to %1").arg(procedureSummaryPath));
            } else {
                appendLog(t("Procedure summary could not be saved."));
            }
        }
        if (closeoutFailed) {
            appendLog(t("Procedure queue stopped, but DUT 5V OFF could not be confirmed: %1")
                          .arg(reason));
            setTranslatedStatus(lastRunValue,
                                "procedure stopped; DUT 5V state unknown", "bad");
        } else if (success) {
            appendLog(t("Procedure queue completed safely: %1").arg(finalReason));
            setTranslatedStatus(lastRunValue, "procedure complete; DUT 5V off", "ok");
        } else if (cancelled) {
            appendLog(t("Procedure queue cancelled safely; DUT 5V is off."));
            setTranslatedStatus(lastRunValue, "procedure cancelled; DUT 5V off", "warn");
        } else {
            appendLog(t("Procedure queue stopped safely: %1").arg(finalReason));
            setTranslatedStatus(lastRunValue, "procedure failed; DUT 5V off", "bad");
        }
    }

    QString procedureQueueModeName(ProcedureQueueMode mode) const
    {
        switch (mode) {
        case ProcedureQueueMode::Manual:
            return QStringLiteral("manual");
        case ProcedureQueueMode::RunAll:
            return QStringLiteral("run_all");
        case ProcedureQueueMode::SelfTest:
            return QStringLiteral("self_test");
        case ProcedureQueueMode::None:
            break;
        }
        return QStringLiteral("none");
    }

    QString ft601ProfileName() const
    {
        switch (currentFt601Profile) {
        case Ft601UsbProfile::Stock:
            return QStringLiteral("stock");
        case Ft601UsbProfile::Lime:
            return QStringLiteral("lime");
        case Ft601UsbProfile::Absent:
            return QStringLiteral("absent");
        case Ft601UsbProfile::Unknown:
            break;
        }
        return QStringLiteral("unknown");
    }

    QString saveProcedureQueueSummary(
        ProcedureQueueMode mode, int targetIndex, bool success, bool cancelled,
        const QString &reason,
        const QString &outputRoot = QStringLiteral("~/limejig-batch-logs"))
    {
        QDir root(expandUserPath(outputRoot));
        if (!root.mkpath(QStringLiteral("."))) {
            return {};
        }

        QString safeId = cleanupDutId();
        safeId.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]+")),
                       QStringLiteral("-"));
        safeId = safeId.left(64).remove(
            QRegularExpression(QStringLiteral("^-+|-+$")));
        if (safeId.isEmpty()) {
            safeId = QStringLiteral("dut");
        }
        QString runName = procedureQueueRunId + QStringLiteral("-procedure-") + safeId;
        int suffix = 2;
        while (root.exists(runName)) {
            runName = procedureQueueRunId + QStringLiteral("-procedure-") + safeId +
                      QStringLiteral("-%1").arg(suffix++);
        }
        if (!root.mkdir(runName)) {
            return {};
        }
        QDir runDirectory(root.filePath(runName));
        const QString summaryPath = runDirectory.filePath(QStringLiteral("summary.json"));

        QJsonArray steps;
        QJsonArray warnings;
        QJsonArray failures;
        for (int index = 0; index < kProcedureCount; ++index) {
            const QString state = procedureStates.value(index, QStringLiteral("pending"));
            steps.append(QJsonObject{
                {QStringLiteral("index"), index + 1},
                {QStringLiteral("name"), QString::fromUtf8(kProcedureNames[index])},
                {QStringLiteral("state"), state},
                {QStringLiteral("requested"), index <= targetIndex},
            });
            if (state == QStringLiteral("warn")) {
                warnings.append(QStringLiteral("Step %1: %2")
                                    .arg(index + 1)
                                    .arg(QString::fromUtf8(kProcedureNames[index])));
            } else if (state == QStringLiteral("bad")) {
                failures.append(QStringLiteral("Step %1: %2")
                                    .arg(index + 1)
                                    .arg(QString::fromUtf8(kProcedureNames[index])));
            }
        }
        if (!success && failures.isEmpty()) {
            failures.append(reason);
        }

        QJsonObject facts;
        facts.insert(QStringLiteral("run_id"), procedureQueueRunId);
        facts.insert(QStringLiteral("mode"), procedureQueueModeName(mode));
        facts.insert(QStringLiteral("outcome"),
                     cancelled ? QStringLiteral("cancelled")
                               : (success ? QStringLiteral("completed")
                                          : QStringLiteral("failed")));
        facts.insert(QStringLiteral("reason"), reason);
        facts.insert(QStringLiteral("dut_id"), cleanupDutId());
        facts.insert(QStringLiteral("target_step"), targetIndex + 1);
        facts.insert(QStringLiteral("started_at"),
                     procedureQueueStartedAt.toString(Qt::ISODateWithMs));
        facts.insert(QStringLiteral("finished_at"),
                     QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
        facts.insert(QStringLiteral("final_power"), powerBannerState);
        facts.insert(QStringLiteral("startup_high_current_state"), startupHighCurrentState);
        facts.insert(QStringLiteral("ft601_profile"), ft601ProfileName());
        if (currentGraph != nullptr) {
            facts.insert(QStringLiteral("current_graph_summary"), currentGraph->summary());
        }
        if (plateauGraph != nullptr) {
            facts.insert(QStringLiteral("plateau_graph_summary"), plateauGraph->summary());
        }

        QJsonObject summary;
        summary.insert(QStringLiteral("result_type"),
                       QStringLiteral("limejig_11_step_procedure"));
        summary.insert(QStringLiteral("status"), success ? QStringLiteral("pass")
                                                        : QStringLiteral("fail"));
        summary.insert(QStringLiteral("run_dir"), runDirectory.absolutePath());
        summary.insert(QStringLiteral("facts"), facts);
        summary.insert(QStringLiteral("steps"), steps);
        summary.insert(QStringLiteral("warnings"), warnings);
        summary.insert(QStringLiteral("failures"), failures);
        addResultRecordContract(summary, QStringLiteral("limejig-gui-procedure"));

        QSaveFile summaryFile(summaryPath);
        if (!summaryFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
            root.rmdir(runName);
            return {};
        }
        summaryFile.write(QJsonDocument(summary).toJson(QJsonDocument::Indented));
        if (!summaryFile.commit() || !syncCommittedFileAndParent(summaryPath)) {
            QFile::remove(summaryPath);
            root.rmdir(runName);
            return {};
        }
        return summaryPath;
    }

    bool procedureNeedsConfiguredDut(int index) const
    {
        return index >= 3;
    }

    void executeProcedure(int index)
    {
        setProcedureStatus(index, QStringLiteral("running"));
        if (procedureQueueMode == ProcedureQueueMode::SelfTest) {
            procedureQueueSelfTestSteps.append(index);
            if (index == 3 || index == 8 || index == 9) {
                procedureQueueTimerPending = true;
                const int generation = procedureQueueGeneration;
                QTimer::singleShot(25, this, [this, index, generation]() {
                    if (!procedureQueueActive || generation != procedureQueueGeneration) {
                        return;
                    }
                    setProcedureStatus(index, QStringLiteral("ok"));
                    procedureStepSettled(index);
                });
            } else {
                setProcedureStatus(index, QStringLiteral("ok"));
            }
            return;
        }
        if (procedureNeedsConfiguredDut(index) && blockFt601DependentStep(index)) {
            return;
        }
        switch (index) {
        case 0:
            runFixturePowerGate(0);
            break;
        case 1:
            identifyUsb(1);
            break;
        case 2:
            classifyDutState();
            break;
        case 3:
            runFt601RecoveryGate(3);
            break;
        case 4:
            runQspiRestoreGate(4);
            break;
        case 5:
            verifyFt601Config(5);
            break;
        case 6:
            verifyQspiGateware(6);
            break;
        case 7:
            initializeNgAndReadback(7);
            break;
        case 8:
            startVcoRange(8);
            break;
        case 9:
            startOnboardPlateau(9);
            break;
        case 10:
            startFinalBatchAcceptance(10);
            break;
        default:
            setProcedureStatus(index, QStringLiteral("bad"));
            break;
        }
    }

    void forceSafe()
    {
        const bool traceWasActive = suspendLiveCurrentSampling();
        const CommandResult powerOff = runLogged("DUT 5V off", QStringLiteral("limejig"),
                                                {QStringLiteral("power-off-dut")}, 8000, false);
        if (powerOff.exitCode == 0) {
            powerSupported = true;
            dutPowerOn = false;
            setPowerBanner(QStringLiteral("off"));
        }
        finalizeCurrentTrace(traceWasActive,
                             powerOff.exitCode == 0 ? QStringLiteral("pass") : QStringLiteral("fail"),
                             QStringLiteral("safe_state"),
                             powerOff.exitCode == 0 ? QStringLiteral("off") : QStringLiteral("unknown"));
        const CommandResult result = runLogged("safe", QStringLiteral("limejig"),
                                              {QStringLiteral("safe")}, 8000);
        if (result.exitCode == 0) {
            const QString line = compactLine(result.stdoutText);
            setTranslatedStatus(identityValue, line.contains(QStringLiteral("configured=True")) ? "configured safe response" : "safe test firmware", "ok");
        } else {
            setTranslatedStatus(identityValue, "safe command failed", "bad");
        }
    }

    void refreshStatus()
    {
        refreshPowerState();
        const bool ft601AbsentNow = ft601UsbAbsent();
        const CommandResult pico = runLogged("pico status", QStringLiteral("limejig"),
                                            {QStringLiteral("status")}, 8000);
        if (pico.exitCode == 0) {
            const QString line = compactLine(pico.stdoutText);
            setStatus(identityValue, line, "ok");
        } else {
            setTranslatedStatus(identityValue, "not reachable", "bad");
        }

        // With no FT601 USB device there is nothing for either LimeSuite
        // runtime to open.  Treat this as the guarded blank/first-stage state
        // instead of launching discovery tools against a disconnected DUT.
        if (ft601AbsentNow) {
            markEmptyBoardGate(-1);
            return;
        }

        const CommandResult legacy = runLogged("legacy discovery", QStringLiteral("LimeUtil"),
                                              {QStringLiteral("--find")}, 12000);
        if (legacy.exitCode == 0 && legacy.stdoutText.contains(QStringLiteral("LimeSDR"))) {
            const QString serial = firstMatch(legacy.stdoutText, QStringLiteral("serial=([^\\]\\s,]+)"));
            if (serial.isEmpty()) {
                setTranslatedStatus(serialValue, "LimeSDR Mini present", "ok");
            } else {
                setStatus(serialValue, serial, "ok");
            }
            setTranslatedStatus(ft601UsbValue, "FT601 present", "ok");
            setTranslatedStatus(ft601GateValue, "legacy available", "ok");
        } else {
            if (ft601AbsentNow) {
                markEmptyBoardGate(-1);
            } else {
                firstStageBlocked = false;
                setTranslatedStatus(hardwareUidValue, "partial flashed board", "warn");
                setTranslatedStatus(ft601UsbValue, "FT601 present", "ok");
                setTranslatedStatus(ft601GateValue, "FT601 recovery needed", "warn");
            }
        }

        const CommandResult ng = runLogged("NG discovery", QStringLiteral("limeDevice"),
                                          {QStringLiteral("--full")}, 12000);
        if (ng.exitCode == 0 && ng.stdoutText.contains(QStringLiteral("LimeSDR"))) {
            setTranslatedStatus(hardwareUidValue, "flashed/retest board", "ok");
            setTranslatedStatus(limeDeviceValue, "NG visible", "ok");
            applyVersions(ng.stdoutText);
        } else {
            if (firstStageBlocked || ft601AbsentNow) {
                setTranslatedStatus(limeDeviceValue, "not available", "warn");
                markEmptyBoardGate(-1);
            } else {
                setTranslatedStatus(hardwareUidValue, "partial flashed board", "warn");
                setTranslatedStatus(limeDeviceValue, "NG not available", "warn");
            }
        }
    }

    void identifyUsb(int procedureIndex = 1)
    {
        const CommandResult result = runLogged("USB inventory", QStringLiteral("lsusb"), {}, 10000);
        const bool pico = result.stdoutText.contains(QStringLiteral("1209:c0ca")) || result.stdoutText.contains(QStringLiteral("2e8a:0003"));
        const bool dut = result.stdoutText.contains(QStringLiteral("0403:601f"));
        CommandResult descriptors;
        if (dut) {
            descriptors = runLogged("FT601 USB descriptors", QStringLiteral("lsusb"),
                                    {QStringLiteral("-v"), QStringLiteral("-d"),
                                     QStringLiteral("0403:601f")},
                                    10000);
        }
        const Ft601UsbProfile profile = classifyFt601UsbProfile(
            result.stdoutText, descriptors.stdoutText + descriptors.stderrText);
        currentFt601Profile = profile;
        firstStageBlocked = false;
        if (pico) {
            setTranslatedStatus(identityValue, "Pico present", "ok");
        }
        if (dut) {
            if (profile == Ft601UsbProfile::Stock) {
                appendLog(t("Stock FT601 USB profile detected; Step 2 accepts it and FT601 recovery remains the next provisioning gate."));
                setTranslatedStatus(ft601UsbValue, "stock FT601 present", "ok");
                setTranslatedStatus(hardwareUidValue, "fresh DUT / provisioning pending", "warn");
                setTranslatedStatus(ft601GateValue, "stock FT601 accepted; recovery pending", "warn");
                if (startupHighCurrentState) {
                    appendLog(t("Stock FT601 plus the measured high-current startup signature was recognized as a provisioning state; FT601 recovery is required before RF tests."));
                    setTranslatedStatus(hardwareUidValue,
                                        "stock FT601 high-current provisioning state", "warn");
                }
            } else if (profile == Ft601UsbProfile::Lime) {
                setTranslatedStatus(ft601UsbValue, "Lime FT601 present", "ok");
                setTranslatedStatus(hardwareUidValue, "partial/retest pending", "warn");
            } else {
                setTranslatedStatus(ft601UsbValue, "FT601 present; profile pending", "ok");
                setTranslatedStatus(hardwareUidValue, "partial/retest pending", "warn");
            }
        } else if (pico) {
            currentFt601Profile = Ft601UsbProfile::Absent;
            markEmptyBoardGate(procedureIndex);
        } else {
            currentFt601Profile = Ft601UsbProfile::Absent;
            setTranslatedStatus(ft601UsbValue, "FT601 absent", "warn");
            setTranslatedStatus(ft601GateValue, "FT601 absent/unconfigured", "warn");
        }
        setProcedureStatus(procedureIndex, result.exitCode == 0 && pico && dut ? QStringLiteral("ok") : QStringLiteral("warn"));
    }

    void verifySafeInterlock(int procedureIndex = 0)
    {
        appendLog(t("Verifying safe fixture interlock for batch testing."));
        const CommandResult result = runLogged("safe interlock", QStringLiteral("limejig-guarded-check"),
                                              {QStringLiteral("interlock"), QStringLiteral("--dut-id"),
                                               QStringLiteral("gui-panel")},
                                              35000);
        setTranslatedStatus(identityValue,
                            result.exitCode == 0 ? "safe interlock pass" : "safe interlock failed",
                            result.exitCode == 0 ? "ok" : "bad");
        setProcedureStatus(procedureIndex, result.exitCode == 0 ? QStringLiteral("ok") : QStringLiteral("bad"));
    }

    void runFixturePowerGate(int procedureIndex)
    {
        verifySafeInterlock(procedureIndex);
        if (procedureStates.value(procedureIndex) != QStringLiteral("ok")) {
            return;
        }
        armDutPower();
        if (!dutPowerOn || !currentTraceActive || currentGraph == nullptr) {
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
            return;
        }

        setProcedureStatus(procedureIndex, QStringLiteral("running"));
        procedureQueueTimerPending = true;
        const int generation = procedureQueueGeneration;
        QTimer::singleShot(kStartupCurrentGateDelayMs, this,
                           [this, procedureIndex, generation]() {
            if (!procedureQueueActive || generation != procedureQueueGeneration ||
                procedureQueueCurrentIndex != procedureIndex) {
                return;
            }
            procedureQueueTimerPending = false;
            const double averageCurrent =
                currentGraph->recentAverageCurrentMa(kCurrentGateSamples);
            const double maximumCurrent =
                currentGraph->recentMaximumCurrentMa(kCurrentGateSamples);
            const double averageBus = currentGraph->recentAverageBusMv(kCurrentGateSamples);
            const bool sampleFault = currentGraph->recentPowerFault(kCurrentGateSamples);
            if (!dutPowerOn || sampleFault || currentGraph->sampleCount() < 3 ||
                !std::isfinite(averageCurrent) || !std::isfinite(averageBus) ||
                averageBus < kMinimumPoweredBusMv) {
                appendLog(t("Startup current gate failed: samples=%1 average=%2 mA bus=%3 V.")
                              .arg(currentGraph->sampleCount())
                              .arg(averageCurrent, 0, 'f', 1)
                              .arg(averageBus / 1000.0, 0, 'f', 3));
                setTranslatedStatus(dutCurrentValue, "startup current gate failed", "bad");
                setProcedureStatus(procedureIndex, QStringLiteral("bad"));
                procedureStepSettled(procedureIndex);
                return;
            }

            startupHighCurrentState = averageCurrent >= kProvisioningHighCurrentMa;
            appendLog(t("Startup current gate: average %1 mA, peak %2 mA, bus %3 V; %4.")
                          .arg(averageCurrent, 0, 'f', 1)
                          .arg(maximumCurrent, 0, 'f', 1)
                          .arg(averageBus / 1000.0, 0, 'f', 3)
                          .arg(startupHighCurrentState
                                   ? t("high-current provisioning signature retained")
                                   : t("normal powered signature")));
            if (startupHighCurrentState) {
                setTranslatedStatus(dutCurrentValue,
                                    "high-current provisioning state %1 mA", "warn",
                                    {QString::number(averageCurrent, 'f', 1)});
            }
            setProcedureStatus(procedureIndex, QStringLiteral("ok"));
            procedureStepSettled(procedureIndex);
        });
    }

    void classifyDutState()
    {
        appendLog(t("Classifying DUT state as empty, partial, or flashed/retest."));
        // Step 2 already records this condition in the common operator flow.
        // Short-circuit before refreshStatus() so Step 3 never starts a
        // LimeSuite probe when the DUT USB cable/interface is absent.
        if (firstStageBlocked || ft601UsbAbsent()) {
            markEmptyBoardGate(2);
            return;
        }
        refreshStatus();
        if (firstStageBlocked) {
            setProcedureStatus(2, QStringLiteral("warn"));
            return;
        }
        if (startupHighCurrentState && currentFt601Profile == Ft601UsbProfile::Stock) {
            setTranslatedStatus(hardwareUidValue,
                                "stock FT601 high-current provisioning state", "warn");
            setTranslatedStatus(lastRunValue,
                                "high current expected until FT601 recovery", "warn");
        }
        setProcedureStatus(2, QStringLiteral("ok"));
    }

    void readFt601()
    {
        const CommandResult result = runLogged("FT601 read", QStringLiteral("LimeUtil"),
                                              {QStringLiteral("--make=module=FT601")}, 20000);
        if (result.exitCode == 0) {
            const QString serial = firstMatch(result.stdoutText, QStringLiteral("serial\\s+0x([0-9a-fA-F]+)"));
            if (!serial.isEmpty()) {
                setStatus(serialValue, QStringLiteral("0x%1").arg(serial), "ok");
            }
            applyVersions(result.stdoutText);
        } else if (looksLikeNoDut(result.stdoutText + result.stderrText)) {
            markEmptyBoardGate(3);
            return;
        }
        setTranslatedStatus(ft601GateValue,
                            result.exitCode == 0 ? "FT601 open ok" : "FT601 open failed",
                            result.exitCode == 0 ? "ok" : "bad");
        setProcedureStatus(3, result.exitCode == 0 ? QStringLiteral("ok") : QStringLiteral("bad"));
    }

    void verifyFt601Config(int procedureIndex = 7)
    {
        appendLog(t("Running FT601 config verification for batch testing."));
        const CommandResult result = runLogged("FT601 verify", QStringLiteral("limejig-guarded-check"),
                                              {QStringLiteral("ft601"), QStringLiteral("--dut-id"),
                                               QStringLiteral("gui-panel")},
                                              70000);
        const QString combined = result.stdoutText + result.stderrText;
        const QString status = outputValue(combined, QStringLiteral("status"));
        const QString guardResult = outputValue(combined, QStringLiteral("guard_result"));
        if (guardResult == QStringLiteral("empty_board_first_stage_required")) {
            markEmptyBoardGate(procedureIndex);
            return;
        }
        const bool passed = result.exitCode == 0 && (status.isEmpty() || status == QStringLiteral("pass"));
        const bool guarded = result.exitCode == 0 && status == QStringLiteral("guarded");
        setTranslatedStatus(ft601GateValue,
                            passed ? "FT601 verify pass" : (guarded ? "FT601 verify guarded" : "FT601 verify failed"),
                            passed ? "ok" : (guarded ? "warn" : "bad"));
        setProcedureStatus(procedureIndex, passed ? QStringLiteral("ok") : (guarded ? QStringLiteral("warn") : QStringLiteral("bad")));
    }

    void runFt601RecoveryGate(int procedureIndex)
    {
        appendLog(t("Writing FT601 Lime profile when the DUT is still in the fresh/generic FTDI profile."));
        const CommandResult result = runLogged("FT601 recovery", QStringLiteral("limejig-ft601-recover"),
                                              {QStringLiteral("--dut-id"), cleanupDutId(),
                                               QStringLiteral("--execute"),
                                               QStringLiteral("--i-accept-persistent-ft601-write")},
                                              90000, true, true, {}, false);
        const QString combined = result.stdoutText + result.stderrText;
        const QString recoveryResult = outputValue(combined, QStringLiteral("result"));
        const QString serial = outputValue(combined, QStringLiteral("serial"));
        if (!serial.isEmpty()) {
            setStatus(serialValue, serial, "ok");
        }
        if (result.exitCode == 0 && recoveryResult == QStringLiteral("already_lime_configured")) {
            setTranslatedStatus(ft601GateValue, "FT601 Lime profile already configured", "ok");
            setTranslatedStatus(lastRunValue, "FT601 recovery not needed", "ok");
            schedulePostFt601CurrentGate(procedureIndex);
            return;
        }
        if (result.exitCode == 0 &&
            (recoveryResult == QStringLiteral("ft601_lime_profile_written_reenumerated") ||
             recoveryResult == QStringLiteral("ft601_lime_profile_written_power_cycle_required"))) {
            appendLog(t("FT601 restarted on USB and its Lime profile readback passed; DUT 5V remains continuously on."));
            setTranslatedStatus(ft601GateValue,
                                "FT601 Lime profile written; USB restart verified", "ok");
            setTranslatedStatus(lastRunValue,
                                "FT601 recovery done; no 5V cycle", "ok");
            schedulePostFt601CurrentGate(procedureIndex);
            return;
        }
        setTranslatedStatus(ft601GateValue, "FT601 recovery failed", "bad");
        setTranslatedStatus(lastRunValue, "FT601 recovery failed", "bad");
        setProcedureStatus(procedureIndex, QStringLiteral("bad"));
    }

    void schedulePostFt601CurrentGate(int procedureIndex)
    {
        setProcedureStatus(procedureIndex, QStringLiteral("running"));
        procedureQueueTimerPending = true;
        const int generation = procedureQueueGeneration;
        QTimer::singleShot(kPostFt601CurrentGateDelayMs, this,
                           [this, procedureIndex, generation]() {
            if (!procedureQueueActive || generation != procedureQueueGeneration ||
                procedureQueueCurrentIndex != procedureIndex) {
                return;
            }
            procedureQueueTimerPending = false;
            const double averageCurrent = currentGraph == nullptr
                ? std::numeric_limits<double>::quiet_NaN()
                : currentGraph->recentAverageCurrentMa(kCurrentGateSamples);
            const double averageBus = currentGraph == nullptr
                ? std::numeric_limits<double>::quiet_NaN()
                : currentGraph->recentAverageBusMv(kCurrentGateSamples);
            const bool fault = currentGraph != nullptr &&
                               currentGraph->recentPowerFault(kCurrentGateSamples);
            if (!dutPowerOn || currentGraph == nullptr || currentGraph->sampleCount() < 3 ||
                fault || !std::isfinite(averageCurrent) || !std::isfinite(averageBus) ||
                averageBus < kMinimumPoweredBusMv ||
                averageCurrent >= kPostFt601MaximumMa) {
                appendLog(t("FT601 post-restart current gate failed: average %1 mA, bus %2 V. The queue will not enter QSPI or RF testing.")
                              .arg(averageCurrent, 0, 'f', 1)
                              .arg(averageBus / 1000.0, 0, 'f', 3));
                setTranslatedStatus(ft601GateValue,
                                    "FT601 restarted but current did not normalize", "bad");
                setProcedureStatus(procedureIndex, QStringLiteral("bad"));
                procedureStepSettled(procedureIndex);
                return;
            }
            if (startupHighCurrentState) {
                appendLog(t("FT601 recovery normalized the provisioning current from the startup high-current state to %1 mA without cycling DUT 5V.")
                              .arg(averageCurrent, 0, 'f', 1));
            }
            currentFt601Profile = Ft601UsbProfile::Lime;
            setTranslatedStatus(ft601GateValue,
                                "FT601 profile and post-restart current verified", "ok");
            setProcedureStatus(procedureIndex, QStringLiteral("ok"));
            procedureStepSettled(procedureIndex);
        });
    }

    void verifyQspiGateware(int procedureIndex = 7)
    {
        appendLog(t("Running QSPI gateware target verification for batch testing."));
        const CommandResult result = runLogged("QSPI verify", QStringLiteral("limejig-guarded-check"),
                                              {QStringLiteral("qspi"), QStringLiteral("--dut-id"),
                                               QStringLiteral("gui-panel")},
                                              70000);
        const QString combined = result.stdoutText + result.stderrText;
        const QString status = outputValue(combined, QStringLiteral("status"));
        const QString guardResult = outputValue(combined, QStringLiteral("guard_result"));
        if (guardResult == QStringLiteral("empty_board_first_stage_required")) {
            markEmptyBoardGate(procedureIndex);
            return;
        }
        const bool passed = result.exitCode == 0 && (status.isEmpty() || status == QStringLiteral("pass"));
        const bool guarded = result.exitCode == 0 && status == QStringLiteral("guarded");
        setTranslatedStatus(jtagGateValue,
                            passed ? "QSPI target pass" : (guarded ? "QSPI verify guarded" : "QSPI verify failed"),
                            passed ? "ok" : (guarded ? "warn" : "bad"));
        setProcedureStatus(procedureIndex, passed ? QStringLiteral("ok") : (guarded ? QStringLiteral("warn") : QStringLiteral("bad")));
    }

    void runQspiRestoreGate(int procedureIndex)
    {
        appendLog(t("Checking active DUT gateware before QSPI restore."));
        const DutImageInfo activeImage = readCurrentDutImage(false);
        if (activeImage.hasUsableGateware()) {
            setTranslatedStatus(jtagGateValue, "Active gateware %1 present; restore skipped", "ok",
                                {activeImage.gatewareText()});
            setTranslatedStatus(lastRunValue, "QSPI restore not needed", "ok");
            setProcedureStatus(procedureIndex, QStringLiteral("ok"));
            return;
        }

        appendLog(t("Running RP2040-native QSPI restore for blank or partial DUT gateware."));
        appendLog(t("Step 5 owns the required QSPI activation transition: the restore helper returns with DUT 5V off, then the GUI re-arms 5V exactly once."));
        suspendLiveCurrentSampling();
        setPowerBanner(QStringLiteral("switching"));
        QString qspiCurrentProgressBuffer;
        const CommandProgressCallback progressCallback =
            [this, &qspiCurrentProgressBuffer](const QString &stdoutChunk,
                                                const QString &) {
                consumeQspiCurrentProgress(qspiCurrentProgressBuffer, stdoutChunk);
            };
        const CommandResult result = runLogged("QSPI restore", QStringLiteral("limejig-qspi-restore"),
                                              {QStringLiteral("--dut-id"), cleanupDutId(),
                                               QStringLiteral("--execute"),
                                               QStringLiteral("--i-accept-qspi-program")},
                                              960000, true, false, progressCallback, false);
        if (!qspiCurrentProgressBuffer.trimmed().isEmpty()) {
            applyQspiCurrentProgressLine(qspiCurrentProgressBuffer.trimmed());
        }
        const QString combined = result.stdoutText + result.stderrText;
        const QString restoreResult = outputValue(combined, QStringLiteral("result"));
        // The helper owns safe closeout and normally returns with U9 off.  Read
        // the hardware state instead of retaining the pre-service red control.
        refreshPowerState();
        if (result.exitCode == 0) {
            armDutPower();
            if (!dutPowerOn || !currentTraceActive) {
                setTranslatedStatus(jtagGateValue,
                                    "QSPI restore done; activation power gate failed", "bad");
                setTranslatedStatus(lastRunValue,
                                    "QSPI activation failed", "bad");
                setProcedureStatus(procedureIndex, QStringLiteral("bad"));
                return;
            }

            setProcedureStatus(procedureIndex, QStringLiteral("running"));
            procedureQueueTimerPending = true;
            const int generation = procedureQueueGeneration;
            QTimer::singleShot(kQspiActivationDelayMs, this,
                               [this, procedureIndex, generation]() {
                if (!procedureQueueActive || generation != procedureQueueGeneration ||
                    procedureQueueCurrentIndex != procedureIndex) {
                    return;
                }
                procedureQueueTimerPending = false;
                if (!dutPowerOn || currentGraph == nullptr || currentGraph->sampleCount() < 3 ||
                    currentGraph->recentPowerFault(kCurrentGateSamples) ||
                    currentGraph->recentAverageBusMv(kCurrentGateSamples) <
                        kMinimumPoweredBusMv) {
                    setTranslatedStatus(jtagGateValue,
                                        "QSPI restore done; activation current gate failed", "bad");
                    setTranslatedStatus(lastRunValue,
                                        "QSPI activation power invalid", "bad");
                    setProcedureStatus(procedureIndex, QStringLiteral("bad"));
                    procedureStepSettled(procedureIndex);
                    return;
                }

                const DutImageInfo activatedImage = readCurrentDutImage(false);
                if (!activatedImage.hasUsableGateware()) {
                    setTranslatedStatus(jtagGateValue,
                                        "QSPI restore did not activate usable gateware", "bad");
                    setTranslatedStatus(lastRunValue,
                                        "QSPI activation readback failed", "bad");
                    setProcedureStatus(procedureIndex, QStringLiteral("bad"));
                    procedureStepSettled(procedureIndex);
                    return;
                }

                setTranslatedStatus(jtagGateValue,
                                    "QSPI %1 restored and activated", "ok",
                                    {activatedImage.gatewareText()});
                setTranslatedStatus(lastRunValue,
                                    "QSPI restore activation verified", "ok");
                setProcedureStatus(procedureIndex, QStringLiteral("ok"));
                procedureStepSettled(procedureIndex);
            });
        } else if (restoreResult == QStringLiteral("qspi_restore_ft601_prerequisite_failed") ||
                   restoreResult == QStringLiteral("qspi_restore_ft601_power_failed")) {
            setTranslatedStatus(jtagGateValue, "QSPI restore needs FT601 recovery first", "bad");
            setTranslatedStatus(lastRunValue, "QSPI restore guarded by FT601", "bad");
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        } else if (restoreResult == QStringLiteral("qspi_restore_dut_power_contact_lost")) {
            setTranslatedStatus(jtagGateValue, "Reseat DUT: J1.7 5V contact lost", "bad");
            setTranslatedStatus(lastRunValue, "QSPI unchanged; DUT contact dropped", "bad");
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        } else if (restoreResult == QStringLiteral("qspi_restore_vtref_missing")) {
            setTranslatedStatus(jtagGateValue, "Reseat DUT: J1.6 VTREF contact open", "bad");
            setTranslatedStatus(lastRunValue, "QSPI unchanged; JTAG translator stayed disabled", "bad");
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        } else if (restoreResult == QStringLiteral("qspi_restore_unified_firmware_required") ||
                   restoreResult == QStringLiteral("qspi_restore_unified_qspi_unavailable")) {
            setTranslatedStatus(jtagGateValue, "Unified RP2040 firmware required", "bad");
            setTranslatedStatus(lastRunValue, "QSPI restore needs LIMEJ1 firmware", "bad");
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        } else if (restoreResult == QStringLiteral("qspi_restore_erase_failed")) {
            setTranslatedStatus(jtagGateValue, "QSPI erase failed", "bad");
            setTranslatedStatus(lastRunValue, "QSPI restore stopped after erase failure", "bad");
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        } else {
            setTranslatedStatus(jtagGateValue, "QSPI native restore failed", "bad");
            setTranslatedStatus(lastRunValue, "QSPI native restore failed", "bad");
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        }
    }

    void initializeLimeSuiteNg(int procedureIndex = 8)
    {
        const CommandResult result = runLogged(
            "NG init RX",
            QStringLiteral("limeConfig"),
            {QStringLiteral("--initialize"), QStringLiteral("--samplerate=10000000"),
             QStringLiteral("--rxen=1"), QStringLiteral("--rxlo=100000000"),
             QStringLiteral("--rxlpf=5000000"), QStringLiteral("--log=info")},
            45000, true, true);
        setTranslatedStatus(limeDeviceValue,
                            result.exitCode == 0 ? "RX init ok" : "RX init failed",
                            result.exitCode == 0 ? "ok" : "bad");
        setProcedureStatus(procedureIndex, result.exitCode == 0 ? QStringLiteral("ok") : QStringLiteral("bad"));
    }

    bool readVersionsAndTemperature(int procedureIndex = 8, bool updateProcedureStatus = true)
    {
        const DutImageInfo info = readCurrentDutImage(false);
        if (updateProcedureStatus) {
            setProcedureStatus(procedureIndex, info.hasAnyVersion() ? QStringLiteral("ok") : QStringLiteral("bad"));
        }
        return info.hasAnyVersion();
    }

    void initializeNgAndReadback(int procedureIndex)
    {
        initializeLimeSuiteNg(procedureIndex);
        if (procedureStates[procedureIndex] == QStringLiteral("ok")) {
            readVersionsAndTemperature(procedureIndex);
        }
    }

    void finishVcoRange(int procedureIndex, const CommandResult &result)
    {
        const QString combined = result.stdoutText + result.stderrText;
        const QString points = firstMatch(combined, QStringLiteral("points=([0-9]+/[0-9]+)"));
        if (result.exitCode == 0) {
            if (points.isEmpty()) {
                setTranslatedStatus(lastRunValue, "VCO pass", "ok");
            } else {
                setTranslatedStatus(lastRunValue, "VCO pass %1", "ok", {points});
            }
            setProcedureStatus(procedureIndex, QStringLiteral("ok"));
        } else {
            if (points.isEmpty()) {
                setTranslatedStatus(lastRunValue, "VCO failed", "bad");
            } else {
                setTranslatedStatus(lastRunValue, "VCO failed %1", "bad", {points});
            }
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        }
    }

    void startVcoRange(int procedureIndex = 8)
    {
        appendLog(t("Running guarded nonpersistent VCO range sweep."));
        const bool started = startAsyncLogged(
            "VCO range",
            QStringLiteral("limejig-vco-range"),
            {QStringLiteral("--dut-id"), QStringLiteral("gui-panel")},
            420000,
            true,
            {},
            [this, procedureIndex](const CommandResult &result) {
                finishVcoRange(procedureIndex, result);
                procedureStepSettled(procedureIndex);
            });
        if (!started) {
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        }
    }

    void applyPlateauProgressLine(const QString &line)
    {
        const QString prefix = QStringLiteral("plateau_progress=");
        if (plateauGraph == nullptr || !line.startsWith(prefix)) {
            return;
        }
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(
            line.mid(prefix.size()).toUtf8(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) {
            return;
        }
        const QJsonObject progress = document.object();
        const QJsonValue tx2Value = progress.value(QStringLiteral("tx2_lnaw_dbfs"));
        const QJsonValue tx1Value = progress.value(QStringLiteral("tx1_lnah_dbfs"));
        if (!tx2Value.isDouble() || !tx1Value.isDouble()) {
            return;
        }
        const QJsonValue temperatureValue = progress.value(QStringLiteral("temp_c"));
        const double temperature = temperatureValue.isDouble()
            ? temperatureValue.toDouble()
            : std::numeric_limits<double>::quiet_NaN();
        const QJsonValue maximumTemperatureValue =
            progress.value(QStringLiteral("max_acceptance_temp_c"));
        const double maximumTemperature = maximumTemperatureValue.isDouble()
            ? maximumTemperatureValue.toDouble()
            : std::numeric_limits<double>::quiet_NaN();
        const QJsonObject progressWindow =
            progress.value(QStringLiteral("tx2_lnaw_acceptance_window_dbfs")).toObject();
        double policyMinimum = std::numeric_limits<double>::quiet_NaN();
        double policyMaximum = std::numeric_limits<double>::quiet_NaN();
        numericWindow(progressWindow, &policyMinimum, &policyMaximum);
        const bool tx2Edge =
            progress.value(QStringLiteral("tx2_lnaw_edge_exception")).toBool(false) ||
            progress.value(QStringLiteral("tx2_lnaw_status")).toString() == QStringLiteral("edge") ||
            progress.value(QStringLiteral("rf_policy_status")).toString() == QStringLiteral("edge");
        const bool appended = plateauGraph->appendLivePlateauRow(
            progress.value(QStringLiteral("idx")).toInt(plateauGraph->plateauRowCount() + 1),
            temperature,
            tx2Value.toDouble(),
            tx1Value.toDouble(),
            progress.value(QStringLiteral("accepted")).toBool(false),
            progress.value(QStringLiteral("under_temperature")).toBool(false),
            tx2Edge,
            progress.value(QStringLiteral("hardware")).toInt(-1),
            policyMinimum,
            policyMaximum,
            maximumTemperature,
            progress.value(QStringLiteral("run_id")).toString());
        if (appended && std::isfinite(temperature)) {
            const bool hot = std::isfinite(maximumTemperature) && temperature >= maximumTemperature;
            setStatus(boardTempValue, QStringLiteral("%1 C").arg(temperature, 0, 'f', 1),
                      hot ? "warn" : "ok");
        }
    }

    void applyQspiCurrentProgressLine(const QString &line)
    {
        if (currentGraph == nullptr ||
            !line.startsWith(QStringLiteral("qspi_current_sample ")) ||
            tokenValue(line, QStringLiteral("ina")) != QStringLiteral("ok") ||
            tokenValue(line, QStringLiteral("power")) != QStringLiteral("on")) {
            return;
        }

        bool currentOk = false;
        bool busOk = false;
        bool powerOk = false;
        const double current = tokenValue(line, QStringLiteral("current_ma")).toDouble(&currentOk);
        const double bus = tokenValue(line, QStringLiteral("bus_mv")).toDouble(&busOk);
        const double power = tokenValue(line, QStringLiteral("power_mw")).toDouble(&powerOk);
        if (!currentOk || !busOk || !powerOk) {
            return;
        }

        if (!currentGraph->isLive()) {
            currentGraph->beginLiveTrace(cleanupDutId(), QDateTime::currentMSecsSinceEpoch());
        }
        dutPowerOn = true;
        const bool fault = tokenValue(line, QStringLiteral("fault")) == QStringLiteral("1");
        const bool alert = tokenValue(line, QStringLiteral("alert")) == QStringLiteral("1");
        const bool cm5Fault =
            tokenValue(line, QStringLiteral("cm5_usb_fault")) == QStringLiteral("1");
        bool sequenceOk = false;
        const quint64 sequence =
            tokenValue(line, QStringLiteral("sequence")).toULongLong(&sequenceOk);
        if (!sequenceOk || sequence > currentLastSequence) {
            currentGraph->appendLiveSample(QDateTime::currentMSecsSinceEpoch(), current, bus, power,
                                           fault, alert, cm5Fault);
            if (sequenceOk) {
                currentLastSequence = sequence;
            }
        }
        setStatus(dutCurrentValue,
                  QStringLiteral("%1 mA @ %2 V").arg(current, 0, 'f', 1).arg(
                      bus / 1000.0, 0, 'f', 3),
                  (fault || cm5Fault) ? "bad" : (alert ? "warn" : "ok"));
    }

    void consumeQspiCurrentProgress(QString &buffer, const QString &chunk)
    {
        buffer += chunk;
        int newline = -1;
        while ((newline = buffer.indexOf(QLatin1Char('\n'))) >= 0) {
            QString line = buffer.left(newline).trimmed();
            buffer.remove(0, newline + 1);
            if (line.endsWith(QLatin1Char('\r'))) {
                line.chop(1);
            }
            applyQspiCurrentProgressLine(line);
        }
    }

    void consumePlateauProgress(QString &buffer, const QString &chunk)
    {
        buffer += chunk;
        int newline = -1;
        while ((newline = buffer.indexOf(QLatin1Char('\n'))) >= 0) {
            QString line = buffer.left(newline).trimmed();
            buffer.remove(0, newline + 1);
            if (line.endsWith(QLatin1Char('\r'))) {
                line.chop(1);
            }
            applyPlateauProgressLine(line);
        }
    }

    void finishOnboardPlateau(int procedureIndex, const CommandResult &result)
    {
        if (!asyncPlateauProgressBuffer.trimmed().isEmpty()) {
            applyPlateauProgressLine(asyncPlateauProgressBuffer.trimmed());
        }
        asyncPlateauProgressBuffer.clear();
        if (currentGraph != nullptr) {
            currentGraph->endPlateauMarker(QDateTime::currentMSecsSinceEpoch());
        }
        const QString combined = result.stdoutText + result.stderrText;
        applyVersions(combined);
        bool graphOk = updatePlateauGraphFromOutput(combined, false);
        if (!graphOk && plateauGraph != nullptr) {
            plateauGraph->finishLivePlateau(result.exitCode == 0 ? QStringLiteral("warn")
                                                                  : QStringLiteral("fail"));
            graphOk = plateauGraph->hasData();
        }
        applyPlateauTemperatureFromGraph();
        if (tokenValue(combined, QStringLiteral("vctcxo_bom_exception")) == QStringLiteral("1")) {
            appendLog(t("HW7/v2.4 VCTCXO legacy range failure is a BOM exception, not a DUT failure."));
        }
        const bool tx2LnawEdgeException =
            tokenValue(combined, QStringLiteral("tx2_lnaw_edge_exception")) == QStringLiteral("1");
        const bool tx2LnawOutlierToleranceUsed =
            tokenValue(combined, QStringLiteral("tx2_lnaw_outlier_tolerance_used")) ==
            QStringLiteral("1");
        if (tx2LnawEdgeException) {
            appendLog(t("HW7/v2.4 TX2/LNA_W is in the validated onboard-loopback edge band; this is a design/test-margin warning, not a DUT failure."));
            setTranslatedStatus(lastRunValue, "TX2/LNAW edge margin; DUT not failed", "warn");
        }
        if (tx2LnawOutlierToleranceUsed) {
            appendLog(t("One isolated HW7/v2.4 TX2/LNA_W amplitude point was tolerated; repeated, severe, missing, or wrong-tone points still fail."));
            setTranslatedStatus(lastRunValue, "TX2/LNAW single outlier tolerated; DUT not failed", "warn");
        }
        readVersionsAndTemperature(procedureIndex, false);
        if (result.exitCode == 0 && !graphOk) {
            appendLog(t("Plateau graph missing soak data."));
        }
        setProcedureStatus(
            procedureIndex,
            result.exitCode == 0
                ? (graphOk && !tx2LnawEdgeException && !tx2LnawOutlierToleranceUsed
                       ? QStringLiteral("ok")
                       : QStringLiteral("warn"))
                : QStringLiteral("bad"));
    }

    void startOnboardPlateau(int procedureIndex = 9)
    {
        setProcedureStatus(procedureIndex, QStringLiteral("running"));
        appendLog(t("Running user-defined onboard plateau to thermal equilibrium."));
        if (plateauGraph != nullptr) {
            plateauGraph->beginLivePlateau();
        }
        if (currentGraph != nullptr) {
            currentGraph->beginPlateauMarker(QDateTime::currentMSecsSinceEpoch());
        }
        asyncPlateauProgressBuffer.clear();
        const bool started = startAsyncLogged(
            "onboard plateau",
            QStringLiteral("limejig-onboard-plateau"),
            {QStringLiteral("--dut-id"), cleanupDutId(),
             QStringLiteral("--max-iters"), QStringLiteral("160")},
            1200000,
            true,
            [this](const QString &stdoutChunk, const QString &) {
                consumePlateauProgress(asyncPlateauProgressBuffer, stdoutChunk);
            },
            [this, procedureIndex](const CommandResult &result) {
                finishOnboardPlateau(procedureIndex, result);
                procedureStepSettled(procedureIndex);
            });
        if (!started) {
            if (currentGraph != nullptr) {
                currentGraph->endPlateauMarker(QDateTime::currentMSecsSinceEpoch());
            }
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        }
    }

    void finishFinalBatchAcceptance(int procedureIndex, const CommandResult &result)
    {
        const QString combined = result.stdoutText + result.stderrText;
        applyVersions(combined);
        // Step 10 owns the thermal plateau graph. Step 11's one-shot NG RX
        // capture remains in its batch record; replacing the graph here would
        // discard the live plateau evidence the operator just watched.
        applyPlateauTemperatureFromGraph();
        readVersionsAndTemperature(procedureIndex, false);
        if (result.exitCode == 0) {
            setTranslatedStatus(lastRunValue, "final acceptance pass", "ok");
        } else {
            setTranslatedStatus(lastRunValue, "final acceptance failed", "bad");
        }
        setProcedureStatus(procedureIndex, result.exitCode == 0 ? QStringLiteral("ok") : QStringLiteral("bad"));
    }

    void startFinalBatchAcceptance(int procedureIndex = 10)
    {
        appendLog(t("Running final batch acceptance smoke test."));
        const bool started = startAsyncLogged(
            "final batch acceptance",
            QStringLiteral("limejig-batch-dut"),
            {QStringLiteral("--dut-id"), cleanupDutId()},
            420000,
            true,
            {},
            [this, procedureIndex](const CommandResult &result) {
                finishFinalBatchAcceptance(procedureIndex, result);
                procedureStepSettled(procedureIndex);
            });
        if (!started) {
            setProcedureStatus(procedureIndex, QStringLiteral("bad"));
        }
    }

    QString cleanupDutId() const
    {
        if (serialValue == nullptr) {
            return QStringLiteral("gui-panel");
        }
        const QString serial = serialValue->text().trimmed();
        if (serial.startsWith(QStringLiteral("CT"))) {
            return serial;
        }
        return QStringLiteral("gui-panel");
    }

    CommandResult runFactoryClear(const char *titleSource, const QStringList &extraArgs)
    {
        QStringList args = {QStringLiteral("--dut-id"), cleanupDutId(),
                            QStringLiteral("--execute"), QStringLiteral("--i-accept-factory-clear")};
        args.append(extraArgs);
        appendLog(t("Service action owns DUT 5V and will return it to OFF before the command completes."));
        suspendLiveCurrentSampling();
        setPowerBanner(QStringLiteral("switching"));
        const CommandResult result = runLogged(titleSource, QStringLiteral("limejig-factory-clear"), args, 420000);
        refreshPowerState();

        const QString combined = result.stdoutText + result.stderrText;
        const QString summaryPath = firstMatch(combined, QStringLiteral("summary=(\\S+)"));
        if (!summaryPath.isEmpty()) {
            appendLog(t("%1 summary %2").arg(t(titleSource), summaryPath));
        }
        return result;
    }

    void runFt601FactoryReset()
    {
        appendLog(t("Running FT601-only factory reset."));
        appendLog(t("Resetting FT601 defaults removes the assigned serial; treat the DUT as a new board after power cycle."));
        const CommandResult result = runFactoryClear("FT601 default reset", {QStringLiteral("--no-erase-qspi")});
        const QString combined = result.stdoutText + result.stderrText;

        if (result.exitCode == 0) {
            setTranslatedStatus(ft601GateValue, "FT601 defaults reset; power cycle", "warn");
            setTranslatedStatus(jtagGateValue, "QSPI not erased", "warn");
            setTranslatedStatus(lastRunValue, "FT601 reset done; power cycle", "warn");
        } else if (combined.contains(QStringLiteral("did not appear after DUT 5 V was armed"))) {
            setTranslatedStatus(ft601GateValue, "FT601 absent after guarded 5V arm", "bad");
            setTranslatedStatus(lastRunValue, "FT601 reset blocked: no USB DUT", "bad");
        } else {
            setTranslatedStatus(ft601GateValue, "FT601 reset failed", "bad");
            setTranslatedStatus(lastRunValue, "FT601 reset failed", "bad");
        }
    }

    void runQspiFactoryErase()
    {
        appendLog(t("Running DUT QSPI erase workflow."));
        appendLog(t("Unified RP2040 firmware keeps one guarded power session and returns U11 to safe."));
        const CommandResult result = runFactoryClear("DUT QSPI erase", {QStringLiteral("--no-reset-ft601-default")});
        const QString combined = result.stdoutText + result.stderrText;

        if (result.exitCode == 0) {
            setTranslatedStatus(jtagGateValue, "QSPI erase done; power cycle", "warn");
            setTranslatedStatus(lastRunValue, "QSPI erase done; power cycle", "warn");
        } else if (combined.contains(QStringLiteral("factory_clear_unified_firmware_required"))) {
            setTranslatedStatus(jtagGateValue, "Unified RP2040 firmware required", "bad");
            setTranslatedStatus(ft601GateValue, "FT601 not changed", "warn");
            setTranslatedStatus(lastRunValue, "QSPI erase needs LIMEJ1 firmware", "bad");
        } else if (combined.contains(QStringLiteral("factory_clear_qspi_vtref_missing"))) {
            setTranslatedStatus(jtagGateValue, "QSPI erase blocked: DUT VTREF missing", "bad");
            setTranslatedStatus(ft601GateValue, "FT601 not changed", "warn");
            setTranslatedStatus(lastRunValue, "QSPI JTAG translator stayed disabled", "bad");
        } else if (combined.contains(QStringLiteral("factory_clear_qspi_recovery_missing"))) {
            setTranslatedStatus(jtagGateValue, "QSPI recovery gate blocked", "bad");
            setTranslatedStatus(ft601GateValue, "FT601 not changed", "warn");
            setTranslatedStatus(lastRunValue, "QSPI erase recovery missing", "bad");
        } else if (combined.contains(QStringLiteral("factory_clear_qspi_detect_failed"))) {
            setTranslatedStatus(jtagGateValue, "QSPI detect failed", "bad");
            setTranslatedStatus(ft601GateValue, "FT601 not changed", "warn");
            setTranslatedStatus(lastRunValue, "QSPI detect failed", "bad");
        } else if (combined.contains(QStringLiteral("factory_clear_qspi_protected"))) {
            setTranslatedStatus(jtagGateValue, "QSPI flash protected", "bad");
            setTranslatedStatus(ft601GateValue, "FT601 not changed", "warn");
            setTranslatedStatus(lastRunValue, "QSPI flash protected", "bad");
        } else if (combined.contains(QStringLiteral("factory_clear_qspi_erase_failed"))) {
            setTranslatedStatus(jtagGateValue, "QSPI erase failed", "bad");
            setTranslatedStatus(ft601GateValue, "FT601 not changed", "warn");
            setTranslatedStatus(lastRunValue, "QSPI erase failed", "bad");
        } else {
            setTranslatedStatus(jtagGateValue, "QSPI erase failed", "bad");
            setTranslatedStatus(lastRunValue, "QSPI erase failed", "bad");
        }
    }

    void dutReplaced()
    {
        appendLog(t("DUT replacement recorded."));
        turnDutPowerOff();
        resetDutFields();
        if (plateauGraph != nullptr) {
            plateauGraph->clearGraph(t("No plateau data"));
        }
        if (currentGraph != nullptr) {
            currentGraph->clearGraph(t("No 5V current profile data"));
        }
        for (int i = 0; i < kProcedureCount; ++i) {
            setProcedureStatus(i, QStringLiteral("pending"));
        }
        forceSafe();
    }

    bool updatePlateauGraphFromOutput(const QString &text, bool allowLatest = true)
    {
        if (plateauGraph == nullptr) {
            return false;
        }
        const QString summaryPath = firstMatch(text, QStringLiteral("summary=(\\S+)"));
        if (!summaryPath.isEmpty() && plateauGraph->loadSummary(summaryPath)) {
            appendLog(t("Plateau graph updated from %1").arg(summaryPath));
            return true;
        }
        if (allowLatest && plateauGraph->loadLatestBatchGraph()) {
            appendLog(t("Plateau graph updated from latest batch run."));
            return true;
        }
        return false;
    }

    bool updateCurrentGraphFromOutput(const QString &text)
    {
        if (currentGraph == nullptr) {
            return false;
        }
        const QString summaryPath = firstMatch(text, QStringLiteral("summary=(\\S+)"));
        if (!summaryPath.isEmpty() && currentGraph->loadSummary(summaryPath)) {
            appendLog(t("5V current graph updated from %1").arg(summaryPath));
            return true;
        }
        if (currentGraph->loadLatestCurrentProfile()) {
            appendLog(t("5V current graph updated from latest current profile."));
            return true;
        }
        return false;
    }

    void applyPlateauTemperatureFromGraph()
    {
        if (plateauGraph == nullptr) {
            return;
        }
        const QString latestTemp = plateauGraph->latestTemperatureText();
        if (!latestTemp.isEmpty()) {
            setStatus(boardTempValue, latestTemp, "ok");
        }
    }

    DutImageInfo parseDutImage(const QString &text) const
    {
        constexpr auto ci = QRegularExpression::CaseInsensitiveOption;
        DutImageInfo info;
        info.firmware = cleanParsedToken(firstMatch(text,
            QStringLiteral("(?:Firmware[_\\s]+version|firmware|FW)\\s*[=:]?\\s*(\\S+)"), ci));
        info.hardware = cleanParsedToken(firstMatch(text,
            QStringLiteral("(?:Hardware[_\\s]+version|hardware|HW)\\s*[=:]?\\s*(\\S+)"), ci));
        info.gateware = cleanParsedToken(firstMatch(text,
            QStringLiteral("(?:Gateware[_\\s]+version|gateware|GW)\\s*[=:]?\\s*(\\S+)"), ci));
        info.gatewareRevision = cleanParsedToken(firstMatch(text,
            QStringLiteral("Gateware[_\\s]+revision\\s*[=:]?\\s*(\\S+)"), ci));
        info.temperatureC = cleanParsedToken(firstMatch(text,
            QStringLiteral("Temperature[^\\n:]*:?\\s*([0-9]+(?:\\.[0-9]+)?)"), ci));
        return info;
    }

    QString displayField(const QString &text) const
    {
        return text.isEmpty() ? QStringLiteral("?") : text;
    }

    void applyDutImage(const DutImageInfo &info)
    {
        if (!info.hasAnyVersion()) {
            setTranslatedStatus(versionsValue, "version parse pending", "warn");
        } else {
            setTranslatedStatus(versionsValue, "FW %1 / GW %2 / HW %3", "ok",
                                {displayField(info.firmware), displayField(info.gatewareText()),
                                 displayField(info.hardware)});
        }

        if (!info.temperatureC.isEmpty()) {
            setTranslatedStatus(boardTempValue, "%1 C", "ok", {info.temperatureC});
        }
    }

    DutImageInfo readCurrentDutImage(bool updateLastRun)
    {
        const CommandResult ng = runLogged("versions and temperature", QStringLiteral("limeDevice"),
                                           {QStringLiteral("--full")}, 20000, updateLastRun, true);
        DutImageInfo info = parseDutImage(ng.stdoutText + ng.stderrText);
        if (ng.exitCode == 0 && info.hasAnyVersion()) {
            setTranslatedStatus(limeDeviceValue, "NG visible", "ok");
            applyDutImage(info);
            return info;
        }

        const CommandResult legacy = runLogged("legacy readback", QStringLiteral("LimeUtil"),
                                               {QStringLiteral("--make=module=FT601")}, 20000,
                                               updateLastRun, true);
        info = parseDutImage(legacy.stdoutText + legacy.stderrText);
        if (legacy.exitCode == 0 && info.hasAnyVersion()) {
            setTranslatedStatus(ft601GateValue, "legacy available", "ok");
            applyDutImage(info);
            return info;
        }

        applyDutImage(info);
        return info;
    }

    void applyVersions(const QString &text)
    {
        applyDutImage(parseDutImage(text));
    }

    bool kiosk = false;
    QString currentLanguage;
    QTranslator translator;
    bool translatorInstalled = false;
    bool busyActive = false;
    bool firstStageBlocked = false;
    bool powerSupported = false;
    bool dutPowerOn = false;
    bool currentTraceActive = false;
    bool currentSamplingAllowedWhileBusy = false;
    bool currentSampleRequestPending = false;
    bool currentSampleTimedOut = false;
    bool asyncCommandActive = false;
    bool asyncCommandFailedToStart = false;
    bool asyncPreviousBusyPlotting = false;
    bool startupHighCurrentState = false;
    bool procedureQueueActive = false;
    bool procedureQueueCancelRequested = false;
    bool procedureQueueTimerPending = false;
    bool procedureQueueSelfTestNoSideEffects = false;
    int currentSampleConsecutiveErrors = 0;
    int procedureQueueNextIndex = 0;
    int procedureQueueTargetIndex = -1;
    int procedureQueueCurrentIndex = -1;
    int procedureQueueGeneration = 0;
    quint64 currentLastSequence = 0;
    quint64 currentDroppedSeen = 0;
    Ft601UsbProfile currentFt601Profile = Ft601UsbProfile::Unknown;
    ProcedureQueueMode procedureQueueMode = ProcedureQueueMode::None;
    QVector<int> procedureQueueSelfTestSteps;
    std::function<void(bool)> procedureQueueSelfTestFinished;
    CommandResult asyncCommandResult;
    QByteArray asyncCommandTitleSource;
    CommandProgressCallback asyncCommandProgressCallback;
    AsyncCommandFinishedCallback asyncCommandFinishedCallback;
    QString asyncPlateauProgressBuffer;
    QString procedureQueueFailureReason;
    QString procedureQueueRunId;
    QString powerBannerState = QStringLiteral("unknown");
    QDateTime procedureQueueStartedAt;
    QByteArray busyTitleSource;
    QVector<StoredStatusText> dutStatusTexts;

    QLabel *titleLabel = nullptr;
    QLabel *busyLabel = nullptr;
    QPushButton *languageButton = nullptr;
    QPushButton *runAllButton = nullptr;
    QPushButton *ft601ClearButton = nullptr;
    QPushButton *qspiClearButton = nullptr;
    QGroupBox *procedureBox = nullptr;
    QGroupBox *dutBox = nullptr;
    QGroupBox *plateauBox = nullptr;
    QGroupBox *currentBox = nullptr;
    QGroupBox *logBox = nullptr;
    QTabWidget *rightTabs = nullptr;
    QWidget *graphsTab = nullptr;
    QWidget *dutLogTab = nullptr;

    QVector<QPushButton *> procedureButtons;
    QVector<QLabel *> procedureStateLabels;
    QVector<QString> procedureStates;
    QCheckBox *runMissingBox = nullptr;
    QPushButton *dutReplacedButton = nullptr;
    QPushButton *clearButton = nullptr;

    QVector<QLabel *> dutNameLabels;
    QLabel *hardwareUidValue = nullptr;
    QLabel *identityValue = nullptr;
    QLabel *ft601UsbValue = nullptr;
    QLabel *ft601GateValue = nullptr;
    QLabel *serialValue = nullptr;
    QLabel *jtagGateValue = nullptr;
    QLabel *limeDeviceValue = nullptr;
    QLabel *versionsValue = nullptr;
    QLabel *boardTempValue = nullptr;
    QLabel *lastRunValue = nullptr;
    QLabel *dutPowerValue = nullptr;
    QLabel *dutCurrentValue = nullptr;
    PlateauGraphWidget *plateauGraph = nullptr;
    CurrentGraphWidget *currentGraph = nullptr;
    QTimer *currentSampleTimer = nullptr;
    QTimer *currentSampleWatchdog = nullptr;
    QProcess *currentSampleProcess = nullptr;
    QProcess *asyncCommandProcess = nullptr;
    QTimer *asyncCommandTimeout = nullptr;
    QPlainTextEdit *log = nullptr;
};

int main(int argc, char **argv)
{
    bool selfTestRequested = false;
    for (int index = 1; index < argc; ++index) {
        if (QByteArray(argv[index]) == QByteArrayLiteral("--self-test")) {
            selfTestRequested = true;
            break;
        }
    }
    if (selfTestRequested) {
        // A build/test gate must never map a window onto the developer desktop.
        // Set the QPA backend before QApplication selects its platform plugin.
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    }

    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("limejig-gui"));
    QApplication::setApplicationDisplayName(QStringLiteral("LimeSDR Mini V2 Test"));
    QApplication::setApplicationVersion(QStringLiteral("0.1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("LimeSDR Mini V2 Test operator panel"));
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption kioskOption(QStringLiteral("kiosk"), QStringLiteral("start fullscreen"));
    const QCommandLineOption selfTestOption(QStringLiteral("self-test"), QStringLiteral("verify GUI runtime setup and exit"));
    const QCommandLineOption languageOption(QStringLiteral("language"), QStringLiteral("load translation language"), QStringLiteral("locale"));
    parser.addOption(kioskOption);
    parser.addOption(selfTestOption);
    parser.addOption(languageOption);
    parser.process(app);

    QString language = parser.value(languageOption);
    if (language.isEmpty()) {
        language = QString::fromLocal8Bit(qgetenv("LIMEJIG_LANGUAGE"));
    }

    bool translatorLoaded = false;
    QTranslator translator;
    if (!language.isEmpty()) {
        translatorLoaded = translator.load(QStringLiteral("limejig_%1").arg(language), translationDirectory());
        if (translatorLoaded && parser.isSet(selfTestOption)) {
            app.installTranslator(&translator);
        }
    }

    if (parser.isSet(selfTestOption)) {
        QTextStream out(stdout);
        out << "limejig-gui self-test ok\n";
        out << "display-name LimeSDR Mini V2 Test\n";
        out << "procedure-count " << kProcedureCount << "\n";
        CurrentGraphWidget eventAwareGraph;
        const qint64 eventAwareStart = QDateTime::currentMSecsSinceEpoch();
        eventAwareGraph.beginLiveTrace(QStringLiteral("event-aware-wait"), eventAwareStart);
        QTimer eventAwareTimer;
        QObject::connect(&eventAwareTimer, &QTimer::timeout, [&eventAwareGraph]() {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            eventAwareGraph.appendLiveSample(now, 100.0, 5000.0, 500.0,
                                             false, false, false);
        });
        eventAwareTimer.start(25);
        QString streamedOutput;
        int progressCallbacks = 0;
        const CommandResult eventAwareWait = runCommand(
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"),
             QStringLiteral("printf 'stream-start\\n'; sleep 0.25; printf 'stream-finish\\n'")},
            1000,
            [&streamedOutput, &progressCallbacks](const QString &stdoutChunk, const QString &) {
                streamedOutput += stdoutChunk;
                ++progressCallbacks;
            });
        eventAwareTimer.stop();
        if (eventAwareWait.exitCode != 0 || eventAwareGraph.sampleCount() < 3 ||
            eventAwareGraph.latestElapsedSeconds() < 0.1 || progressCallbacks < 2 ||
            !streamedOutput.contains(QStringLiteral("stream-start")) ||
            !streamedOutput.contains(QStringLiteral("stream-finish"))) {
            out << "sample event-aware busy plotting failed\n";
            return 32;
        }
        out << "sample event-aware busy plotting " << eventAwareGraph.sampleCount()
            << " samples and " << progressCallbacks << " streamed updates while command active\n";

        if (kBusyWaitEventFlags.testFlag(QEventLoop::ExcludeUserInputEvents)) {
            out << "sample busy user-input policy failed\n";
            return 35;
        }

        QTabWidget inputAwareTabs;
        inputAwareTabs.setAttribute(Qt::WA_DontShowOnScreen, true);
        inputAwareTabs.resize(480, 160);
        inputAwareTabs.addTab(new QWidget, QStringLiteral("Graphs"));
        inputAwareTabs.addTab(new QWidget, QStringLiteral("DUT / Procedure Log"));
        inputAwareTabs.show();
        QApplication::processEvents();
        QTabBar *inputAwareTabBar = inputAwareTabs.tabBar();
        const QPoint tabPoint = inputAwareTabBar->tabRect(1).center();
        const QPoint globalTabPoint = inputAwareTabBar->mapToGlobal(tabPoint);
        QCoreApplication::postEvent(
            inputAwareTabBar,
            new QMouseEvent(QEvent::MouseButtonPress, QPointF(tabPoint),
                            QPointF(globalTabPoint), Qt::LeftButton,
                            Qt::LeftButton, Qt::NoModifier));
        QCoreApplication::postEvent(
            inputAwareTabBar,
            new QMouseEvent(QEvent::MouseButtonRelease, QPointF(tabPoint),
                            QPointF(globalTabPoint), Qt::LeftButton,
                            Qt::NoButton, Qt::NoModifier));
        const CommandResult inputAwareWait = runCommand(
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"), QStringLiteral("sleep 0.15")}, 1000);
        if (inputAwareWait.exitCode != 0 || inputAwareTabs.currentIndex() != 1) {
            out << "sample busy tab switching failed\n";
            return 36;
        }
        out << "sample busy tab switching ok; user input enabled\n";
        const QString stockFt601Inventory =
            QStringLiteral("Bus 004 Device 007: ID 0403:601f Future Technology Devices International, Ltd");
        const QString stockFt601Descriptors =
            QStringLiteral("iManufacturer 1 FTDI\niProduct 2 FTDI SuperSpeed-FIFO Bridge");
        const QString limeFt601Descriptors =
            QStringLiteral("iManufacturer 1 Lime Micro\niProduct 2 LimeSDR Mini");
        if (classifyFt601UsbProfile(stockFt601Inventory, stockFt601Descriptors) !=
                Ft601UsbProfile::Stock ||
            classifyFt601UsbProfile(stockFt601Inventory, limeFt601Descriptors) !=
                Ft601UsbProfile::Lime ||
            classifyFt601UsbProfile(QStringLiteral("Bus 001 Device 002: ID 1209:c0ca")) !=
                Ft601UsbProfile::Absent) {
            out << "sample step2 FT601 USB classification failed\n";
            return 39;
        }
        out << "sample step2 stock FT601 accepted; missing USB path remains guarded\n";
        if (!language.isEmpty()) {
            out << "translation " << language << " "
                << (translatorLoaded ? "loaded" : "missing") << "\n";
            if (translatorLoaded) {
                out << "sample Board Procedure "
                    << QCoreApplication::translate("MainWindow", "Board Procedure") << "\n";
                out << "sample Chinese "
                    << QCoreApplication::translate("MainWindow", "Chinese") << "\n";
                app.removeTranslator(&translator);
                // The build gate must exercise widgets and asynchronous state
                // without invoking installed fixture commands on a CM5 builder.
                MainWindow probe(false, language, false);
                const QSize operatorMinimum = probe.minimumSizeHint();
                out << "sample operator-minimum-size " << operatorMinimum.width()
                    << "x" << operatorMinimum.height() << "\n";
                if (operatorMinimum.height() > 1080) {
                    out << "sample operator layout exceeds 1080p height\n";
                    return 48;
                }
                auto *toggle = probe.findChild<QPushButton *>(QStringLiteral("languageToggle"));
                if (toggle == nullptr) {
                    out << "sample language-button missing\n";
                    return 4;
                }
                auto *factoryClear = probe.findChild<QPushButton *>(QStringLiteral("dutCleanupButton"));
                if (factoryClear != nullptr) {
                    out << "sample factory-clear-button still present\n";
                    return 10;
                }
                auto *ft601Clear = probe.findChild<QPushButton *>(QStringLiteral("ft601ClearButton"));
                if (ft601Clear == nullptr) {
                    out << "sample ft601-clear-button missing\n";
                    return 12;
                }
                auto *qspiClear = probe.findChild<QPushButton *>(QStringLiteral("qspiClearButton"));
                if (qspiClear == nullptr) {
                    out << "sample qspi-clear-button missing\n";
                    return 13;
                }
                auto *armPower = probe.findChild<QPushButton *>(QStringLiteral("armPowerButton"));
                if (armPower != nullptr) {
                    out << "sample redundant arm-power-button still present\n";
                    return 17;
                }
                auto *runAll = probe.findChild<QPushButton *>(QStringLiteral("runAllButton"));
                if (runAll == nullptr) {
                    out << "sample run-all-button missing\n";
                    return 42;
                }
                auto *powerBanner = probe.findChild<QLabel *>(QStringLiteral("dutPowerBanner"));
                if (powerBanner != nullptr) {
                    out << "sample redundant dut-power-banner still present\n";
                    return 18;
                }
                if (!probe.validateConsolidatedPowerControlForSelfTest()) {
                    out << "sample consolidated run-all power control failed\n";
                    return 20;
                }
                out << "sample top arm/button banner removed; run-all power states ok\n";
                if (!probe.runNoDutStep3ForSelfTest()) {
                    out << "sample step3 no-DUT guard failed\n";
                    return 37;
                }
                out << "sample step3 no-DUT guard ok; LimeSuite discovery skipped\n";
                if (!probe.rejectBusyKioskCloseForSelfTest()) {
                    out << "sample busy kiosk close guard failed\n";
                    return 38;
                }
                out << "sample busy kiosk close guard ok\n";
                if (!probe.runTrueAsyncProcedureForSelfTest()) {
                    out << "sample true asynchronous procedure failed\n";
                    return 40;
                }
                out << "sample true asynchronous procedure and timer progress ok\n";
                if (!probe.runSynchronousQueueCancellationForSelfTest()) {
                    out << "sample synchronous queue cancellation failed\n";
                    return 47;
                }
                out << "sample synchronous cancellation and persistent-write safe boundary ok\n";
                if (!probe.runQueuedProcedureForSelfTest()) {
                    out << "sample queued eleven-step procedure failed\n";
                    return 43;
                }
                out << "sample queued eleven-step procedure order, async resume, and result record ok\n";
                auto *dutSerial = probe.findChild<QLabel *>(QStringLiteral("dutValue4"));
                if (dutSerial == nullptr) {
                    out << "sample current-dut-serial missing\n";
                    return 6;
                }
                auto *procedure9 = probe.findChild<QPushButton *>(QStringLiteral("procedureButton9"));
                if (procedure9 == nullptr) {
                    out << "sample procedure-entry-9 missing\n";
                    return 44;
                }
                auto *procedure10 = probe.findChild<QPushButton *>(QStringLiteral("procedureButton10"));
                if (procedure10 == nullptr) {
                    out << "sample procedure-entry-10 missing\n";
                    return 8;
                }
                auto *procedure11 = probe.findChild<QPushButton *>(QStringLiteral("procedureButton11"));
                if (procedure11 == nullptr) {
                    out << "sample procedure-entry-11 missing\n";
                    return 16;
                }
                auto *tabs = probe.findChild<QTabWidget *>(QStringLiteral("rightTabs"));
                auto *graphsPane = probe.findChild<QWidget *>(QStringLiteral("graphsTab"));
                auto *dutLogPane = probe.findChild<QWidget *>(QStringLiteral("dutLogTab"));
                auto *graphWidget = probe.findChild<QWidget *>(QStringLiteral("plateauGraph"));
                auto *graph = dynamic_cast<PlateauGraphWidget *>(graphWidget);
                auto *currentWidget = probe.findChild<QWidget *>(QStringLiteral("currentGraph"));
                auto *current = dynamic_cast<CurrentGraphWidget *>(currentWidget);
                auto *dutPanel = probe.findChild<QGroupBox *>(QStringLiteral("dutBox"));
                auto *procedureLog = probe.findChild<QPlainTextEdit *>(QStringLiteral("procedureLog"));
                if (tabs == nullptr || graphsPane == nullptr || dutLogPane == nullptr) {
                    out << "sample right-tabs missing\n";
                    return 21;
                }
                if (tabs->currentIndex() != 0) {
                    out << "sample graphs-tab not default\n";
                    return 22;
                }
                if (graph == nullptr || current == nullptr ||
                    !graphsPane->isAncestorOf(graph) || !graphsPane->isAncestorOf(current)) {
                    out << "sample default graphs incomplete\n";
                    return 23;
                }
                if (dutPanel == nullptr || procedureLog == nullptr ||
                    !dutLogPane->isAncestorOf(dutPanel) || !dutLogPane->isAncestorOf(procedureLog)) {
                    out << "sample DUT-log tab incomplete\n";
                    return 24;
                }
                if (CurrentGraphWidget::kMaximumTimelineSeconds != 1800.0) {
                    out << "sample current timeline is not 30 minutes\n";
                    return 26;
                }
                graph->beginLivePlateau();
                const bool firstPlateauRow = probe.applyPlateauProgressForSelfTest(
                    QStringLiteral(
                        R"(plateau_progress={"run_id":"self-test-live","idx":1,"temp_c":41.0,"tx2_lnaw_dbfs":-29.0,"tx1_lnah_dbfs":-26.0,"accepted":true,"under_temperature":true,"hardware":7,"max_acceptance_temp_c":50.0})"),
                    1);
                const bool secondPlateauRow = probe.applyPlateauProgressForSelfTest(
                    QStringLiteral(
                        R"(plateau_progress={"run_id":"self-test-live","idx":2,"temp_c":42.0,"tx2_lnaw_dbfs":-32.2,"tx1_lnah_dbfs":-25.5,"rf_policy_status":"pass","tx2_lnaw_status":"pass","tx2_lnaw_confirmed_range":true,"accepted":true,"under_temperature":true,"hardware":7,"max_acceptance_temp_c":50.0})"),
                    2);
                if (!firstPlateauRow || !secondPlateauRow || !graph->isLivePlateau() ||
                    graph->plateauRowCount() != 2 ||
                    graph->plateauEdgeRowCount() != 0 ||
                    graph->latestTemperatureText() != QStringLiteral("42.0 C")) {
                    out << "sample live plateau graph update failed\n";
                    return 33;
                }
                graph->finishLivePlateau(QStringLiteral("pass"));
                graph->resize(1000, 300);
                if (graph->isLivePlateau() || graph->grab().isNull()) {
                    out << "sample live plateau graph finish/render failed\n";
                    return 34;
                }
                QTemporaryDir legacyPlateauDirectory;
                QFile legacyPlateauFile(
                    legacyPlateauDirectory.filePath(QStringLiteral("summary.json")));
                if (!legacyPlateauDirectory.isValid() ||
                    !legacyPlateauFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
                    out << "sample legacy plateau fixture creation failed\n";
                    return 40;
                }
                legacyPlateauFile.write(R"({
                    "hardware":7,
                    "status":"pass",
                    "plateau_status":"pass",
                    "rf_plateau_status":"warn",
                    "tx2_lnaw_status":"edge",
                    "tx2_lnaw_edge_exception":true,
                    "plateau_rows":[
                        {"idx":1,"temp_c":41.0,"tx2_lnaw_dbfs":-32.2,"tx1_lnah_dbfs":-26.0,"rf_policy_status":"edge","tx2_lnaw_status":"edge","tx2_lnaw_edge_exception":true,"rf_under_temp_candidate":true},
                        {"idx":2,"temp_c":42.0,"tx2_lnaw_dbfs":-32.0,"tx1_lnah_dbfs":-25.8,"rf_policy_status":"edge","tx2_lnaw_status":"edge","tx2_lnaw_edge_exception":true,"rf_under_temp_candidate":true},
                        {"idx":3,"temp_c":43.0,"tx2_lnaw_dbfs":-31.9,"tx1_lnah_dbfs":-25.7,"rf_policy_status":"edge","tx2_lnaw_status":"edge","tx2_lnaw_edge_exception":true,"rf_under_temp_candidate":true}
                    ],
                    "plateau_gate":{"evidence":{"hw":7,"stable_needed":3,"best_stable_under_temp_rf_rows":3,"rf_plateau_status":"warn","tx2_lnaw_status":"edge","tx2_lnaw_edge_exception":true,"window_dbfs":{"min":-30.0,"max":-10.0},"tx2_lnaw_edge_window_dbfs":{"min":-35.0,"max":-30.0}}}
                })");
                legacyPlateauFile.close();
                PlateauGraphWidget legacyPlateauGraph;
                legacyPlateauGraph.resize(1000, 300);
                if (!legacyPlateauGraph.loadSummary(legacyPlateauFile.fileName()) ||
                    legacyPlateauGraph.plateauRowCount() != 3 ||
                    legacyPlateauGraph.plateauEdgeRowCount() != 0 ||
                    legacyPlateauGraph.grab().isNull()) {
                    out << "sample legacy HW7 edge reclassification failed\n";
                    return 41;
                }
                out << "sample legacy HW7 -32 edge record reclassified as accepted\n";
                const qint64 graphStartMs = QDateTime::currentMSecsSinceEpoch();
                current->beginLiveTrace(QStringLiteral("self-test"), graphStartMs);
                current->appendLiveSample(graphStartMs, 100.0, 5000.0, 500.0, false, false, false);
                current->appendLiveSample(graphStartMs + 3100, 125.0, 4995.0, 624.0, false, false, false);
                current->beginPlateauMarker(graphStartMs + 500);
                if (!current->isLive() || current->sampleCount() != 2 ||
                    current->latestElapsedSeconds() < 3.0 || !current->plateauMarkerActive() ||
                    current->plateauMarkerCount() != 1) {
                    out << "sample current live append failed\n";
                    return 27;
                }
                current->resetLiveTrace();
                if (!current->isLive() || current->sampleCount() != 0 ||
                    !current->plateauMarkerActive() || current->plateauMarkerCount() != 1) {
                    out << "sample current click-reset behavior failed\n";
                    return 28;
                }
                const qint64 resetMs = QDateTime::currentMSecsSinceEpoch();
                const bool qspiCurrentRow = probe.applyQspiCurrentProgressForSelfTest(
                    QStringLiteral(
                        "qspi_current_sample phase=program bytes=4096 total=8192 ina=ok power=on "
                        "current_ma=110.000 bus_mv=5000.000 power_mw=550.000 shunt_uv=55.000 "
                        "fault=0 alert=0 cm5_usb_fault=0 mask=0x0000"),
                    1);
                if (!qspiCurrentRow) {
                    out << "sample step5 owner-stream current update failed\n";
                    return 39;
                }
                current->endPlateauMarker(resetMs + 400);
                current->endLiveTrace(QStringLiteral("pass"));
                current->resize(1000, 300);
                if (current->sampleCount() != 1 || current->isLive() ||
                    current->plateauMarkerActive() || current->plateauMarkerCount() != 1 ||
                    current->grab().isNull()) {
                    out << "sample current live finish failed\n";
                    return 29;
                }
                out << "sample step5 owner-stream current reset-and-resume ok\n";
                QTemporaryDir currentTraceDirectory;
                const QString currentSummaryPath = current->saveLiveTrace(
                    currentTraceDirectory.path(), QStringLiteral("self_test"),
                    QStringLiteral("off"), 250);
                QFile currentSummaryFile(currentSummaryPath);
                if (!currentTraceDirectory.isValid() || currentSummaryPath.isEmpty() ||
                    !currentSummaryFile.open(QIODevice::ReadOnly)) {
                    out << "sample current trace persistence failed\n";
                    return 30;
                }
                const QJsonObject currentSummary =
                    QJsonDocument::fromJson(currentSummaryFile.readAll()).object();
                const QJsonObject currentProvenance =
                    currentSummary.value(QStringLiteral("provenance")).toObject();
                const QJsonObject currentPolicy =
                    currentProvenance.value(QStringLiteral("policy")).toObject();
                if (currentSummary.value(QStringLiteral("profile_type")).toString() !=
                        QStringLiteral("dut_5v_current") ||
                    currentSummary.value(QStringLiteral("record_schema")).toString() !=
                        QStringLiteral("limejig.result/v1") ||
                    !currentSummary.value(QStringLiteral("record_complete")).toBool(false) ||
                    currentPolicy.value(QStringLiteral("sha256")).toString().size() != 64 ||
                    currentSummary.value(QStringLiteral("current_samples")).toArray().size() != 1 ||
                    currentSummary.value(QStringLiteral("current_markers")).toArray().size() != 1 ||
                    currentSummary.value(QStringLiteral("facts")).toObject()
                            .value(QStringLiteral("final_power")).toString() != QStringLiteral("off")) {
                    out << "sample current trace summary schema failed\n";
                    return 31;
                }
                if (!probe.validateConsolidatedPowerControlForSelfTest()) {
                    out << "sample final consolidated run-all power control failed\n";
                    return 20;
                }
                out << "sample window-title-before " << probe.windowTitle() << "\n";
                out << "sample language-button-before " << toggle->text() << "\n";
                out << "sample factory-clear-button removed\n";
                out << "sample ft601-clear-button-before " << ft601Clear->text() << "\n";
                out << "sample qspi-clear-button-before " << qspiClear->text() << "\n";
                out << "sample run-all-button-before " << runAll->text() << "\n";
                out << "sample run-all-power-state-before "
                    << runAll->property("powerState").toString() << "\n";
                out << "sample current-dut-serial-before " << dutSerial->text() << "\n";
                out << "sample procedure-entry-9-before " << procedure9->text() << "\n";
                out << "sample procedure-entry-10-before " << procedure10->text() << "\n";
                out << "sample procedure-entry-11-before " << procedure11->text() << "\n";
                out << "sample default-tab-before " << tabs->tabText(0) << "\n";
                out << "sample detail-tab-before " << tabs->tabText(1) << "\n";
                const QString runAllPowerStateBefore =
                    runAll->property("powerState").toString();
                toggle->click();
                out << "sample window-title-after " << probe.windowTitle() << "\n";
                out << "sample language-button-after " << toggle->text() << "\n";
                out << "sample ft601-clear-button-after " << ft601Clear->text() << "\n";
                out << "sample qspi-clear-button-after " << qspiClear->text() << "\n";
                out << "sample run-all-button-after " << runAll->text() << "\n";
                out << "sample run-all-power-state-after "
                    << runAll->property("powerState").toString() << "\n";
                out << "sample current-dut-serial-after " << dutSerial->text() << "\n";
                out << "sample procedure-entry-9-after " << procedure9->text() << "\n";
                out << "sample procedure-entry-10-after " << procedure10->text() << "\n";
                out << "sample procedure-entry-11-after " << procedure11->text() << "\n";
                out << "sample default-tab-after " << tabs->tabText(0) << "\n";
                out << "sample detail-tab-after " << tabs->tabText(1) << "\n";
                if (dutSerial->text() != QStringLiteral("unknown")) {
                    out << "sample current-dut-serial language-toggle failed\n";
                    return 7;
                }
                if (procedure9->text() != QStringLiteral("Run VCO range")) {
                    out << "sample procedure-entry-9 language-toggle failed\n";
                    return 45;
                }
                if (procedure10->text() != QStringLiteral("Run onboard plateau")) {
                    out << "sample procedure-entry-10 language-toggle failed\n";
                    return 9;
                }
                if (procedure11->text() != QStringLiteral("Run final batch acceptance")) {
                    out << "sample procedure-entry-11 language-toggle failed\n";
                    return 11;
                }
                if (ft601Clear->text() != QStringLiteral("Reset FT601 Defaults")) {
                    out << "sample ft601-clear-button language-toggle failed\n";
                    return 14;
                }
                if (qspiClear->text() != QStringLiteral("Erase QSPI")) {
                    out << "sample qspi-clear-button language-toggle failed\n";
                    return 15;
                }
                if (runAll->text() != QStringLiteral("ARM + RUN ALL")) {
                    out << "sample run-all-button language-toggle failed\n";
                    return 46;
                }
                if ((runAllPowerStateBefore != QStringLiteral("off") &&
                     runAllPowerStateBefore != QStringLiteral("unknown")) ||
                    runAll->property("powerState").toString() != runAllPowerStateBefore) {
                    out << "sample run-all power-state language-toggle failed\n";
                    return 20;
                }
                if (tabs->tabText(0) != QStringLiteral("Graphs") ||
                    tabs->tabText(1) != QStringLiteral("DUT / Procedure Log")) {
                    out << "sample tab language-toggle failed\n";
                    return 25;
                }
                out << "sample plateau-graph " << (graph->hasData() ? "loaded" : "empty") << "\n";
                out << "sample plateau-summary " << graph->summary() << "\n";
                out << "sample current-graph " << (current->hasData() ? "loaded" : "empty") << "\n";
                out << "sample current-summary " << current->summary() << "\n";
                out << "sample current-live timeline-max-seconds "
                    << CurrentGraphWidget::kMaximumTimelineSeconds
                    << " reset-and-resume ok; plateau marker persisted\n";
            }
            return translatorLoaded ? 0 : 3;
        }
        return 0;
    }

    MainWindow window(parser.isSet(kioskOption), language);
    if (parser.isSet(kioskOption)) {
        window.showFullScreen();
    } else {
        window.resize(1360, 900);
        window.show();
    }

    return app.exec();
}
