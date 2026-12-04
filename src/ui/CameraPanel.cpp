#include "CameraPanel.h"

#include "app/AcquisitionEngine.h"
#include "app/AppSettings.h"
#include "ui/CollapsibleSection.h"
#include "ui/Icons.h"
#include "ui/PlatformUi.h"
#include "ui/PanelGroup.h"
#include "ui/SliderSpin.h"
#include "ui/Theme.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QStyle>
#include <QToolButton>
#include <QVBoxLayout>

namespace lm {

CameraPanel::CameraPanel(AcquisitionEngine *engine, QWidget *parent) : QWidget(parent), m_engine(engine)
{
    auto &S = AppSettings::instance();
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // The camera group: the device itself, then what it is set to.
    auto *group = new PanelGroup(tr("Camera"), Icon::Camera, theme().groupCamera, this);
    root->addWidget(group);

    // --- device
    auto *dev = group->addSection(tr("Device"), Icon::Plug);
    m_deviceSection = dev;
    auto *row = new QHBoxLayout;
    m_cameraCombo = new QComboBox(this);
    m_cameraCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_cameraCombo->setMinimumContentsLength(18);
    auto *refresh = new QToolButton(this);
    refresh->setIcon(icon(Icon::Refresh, theme().subText, 15));
    refresh->setToolTip(tr("Search for cameras"));
    row->addWidget(m_cameraCombo, 1);
    row->addWidget(refresh);
    dev->contentLayout()->addLayout(row);
    m_connect = new QPushButton(tr("Connect"), this);
    m_connect->setIcon(icon(Icon::Plug, theme().text, 15));
    dev->contentLayout()->addWidget(m_connect);
    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->hide();
    dev->contentLayout()->addWidget(m_status);
    m_info = new QLabel(this);
    m_info->setObjectName(QStringLiteral("Hint"));
    m_info->setWordWrap(true);
    dev->contentLayout()->addWidget(m_info);
    auto *liveRow = new QHBoxLayout;
    m_live = new QPushButton(tr("Live"), this);
    m_live->setObjectName(QStringLiteral("LiveButton"));
    m_live->setIcon(icon(Icon::Play, theme().text, 15));
    m_live->setCheckable(true);
    m_live->setToolTip(tr("Start/stop live image (F5)"));
    m_freeze = new QPushButton(tr("Freeze"), this);
    m_freeze->setIcon(icon(Icon::Freeze, theme().text, 15));
    m_freeze->setCheckable(true);
    m_freeze->setToolTip(tr("Freeze the displayed image while the camera keeps running (F6)"));
    liveRow->addWidget(m_live);
    liveRow->addWidget(m_freeze);
    dev->contentLayout()->addLayout(liveRow);

    // --- acquisition
    auto *acq = group->addSection(tr("Exposure"), Icon::Exposure);
    m_exposureSection = acq;
    m_resolution = new QComboBox(this);
    auto *resLabel = new QLabel(tr("Image format"), this);
    resLabel->setObjectName(QStringLiteral("ControlLabel"));
    acq->contentLayout()->addWidget(resLabel);
    acq->contentLayout()->addWidget(m_resolution);
    m_exposure = new SliderSpin(tr("Exposure time"), 0.026, 5000.0, 3, this, true, tr(" ms"));
    m_exposure->spinBox()->setMaximum(60000);
    m_exposure->setValue(S.exposureMs);
    acq->contentLayout()->addWidget(m_exposure);
    m_autoExposure = new QCheckBox(tr("Auto exposure"), this);
    m_autoExposure->setChecked(S.autoExposure);
    m_aeOnce = new QPushButton(tr("Once"), this);
    m_aeOnce->setIcon(icon(Icon::Wand, theme().text, 15));
    m_aeOnce->setToolTip(tr("Adjust the exposure once now, then keep it fixed (F8)"));
    auto *aeRow = new QHBoxLayout;
    aeRow->addWidget(m_autoExposure, 1);
    aeRow->addWidget(m_aeOnce);
    acq->contentLayout()->addLayout(aeRow);
    m_aeTarget = new SliderSpin(tr("Auto exposure brightness"), 30, 98, 0, this, false, tr(" %"));
    m_aeTarget->setValue(S.aeTarget * 100);
    m_aeTarget->setDefault(80);
    m_aeTarget->setToolTip(tr("Brightness of the brightest 1% of the image (bright field background)"));
    acq->contentLayout()->addWidget(m_aeTarget);
    m_gain = new SliderSpin(tr("Gain"), 1.0, 16.0, 2, this, true, tr(" ×"));
    m_gain->setToolTip(tr("Amplifies the signal but also the noise. Prefer a longer exposure; keep the gain at 1×."));
    m_gain->setValue(S.gain);
    m_gain->setDefault(1.0);
    acq->contentLayout()->addWidget(m_gain);
    m_aeGain = new QCheckBox(tr("Auto exposure may raise gain"), this);
    m_aeGain->setToolTip(tr("Let automatic exposure increase the gain when a longer exposure is not enough"));
    acq->contentLayout()->addWidget(m_aeGain);
    m_hqPreview = new QCheckBox(tr("Sharper live image"), this);
    m_hqPreview->setToolTip(tr("Uses the same colour reconstruction as captured images. Turn off if the live image is slow."));
    m_hqPreview->setToolTip(tr("Uses the capture-quality demosaicing for the live image (more CPU)"));
    acq->contentLayout()->addWidget(m_hqPreview);

    // --- orientation
    auto *orient = group->addSection(tr("Orientation"), Icon::Orientation, false);
    auto *orow = new QHBoxLayout;
    auto *flipH = new QPushButton(tr("Flip ↔"), this);
    flipH->setToolTip(tr("Mirror the image left/right"));
    auto *flipV = new QPushButton(tr("Flip ↕"), this);
    flipV->setToolTip(tr("Mirror the image top/bottom"));
    auto *rot = new QPushButton(tr("Rotate 90°"), this);
    rot->setIcon(icon(Icon::Reset, theme().text, 15));
    flipH->setCheckable(true);
    flipV->setCheckable(true);
    flipH->setChecked(S.color.flipHorizontal);
    flipV->setChecked(S.color.flipVertical);
    orow->addWidget(flipH);
    orow->addWidget(flipV);
    orow->addWidget(rot);
    orient->contentLayout()->addLayout(orow);

    m_advanced = group->addSection(tr("Camera details"), Icon::Chip, false);

    connect(refresh, &QToolButton::clicked, this, &CameraPanel::refreshCameras);
    connect(m_connect, &QPushButton::clicked, this, &CameraPanel::onConnectClicked);
    connect(m_live, &QPushButton::toggled, this, &CameraPanel::onLiveToggled);
    connect(m_freeze, &QPushButton::toggled, this, [this](bool on) { m_engine->setFrozen(on); });
    connect(m_resolution, &QComboBox::activated, this, [this](int i) {
        Camera *cam = m_engine->camera();
        if (!cam)
            return;
        if (cam->setResolutionIndex(i)) {
            AppSettings::instance().resolutionIndex = i;
            emit message(tr("Image format: %1").arg(m_resolution->currentText()), 3000);
        } else {
            // refused (the camera reports why): show the format that is really in use
            m_resolution->setCurrentIndex(cam->resolutionIndex());
        }
    });
    connect(m_exposure, &SliderSpin::valueChanged, this, [this](double v) {
        m_engine->cancelAutoExposureOnce(); // the user's value wins over a pending "Once"
        if (m_engine->camera())
            m_engine->camera()->setExposure(v);
        AppSettings::instance().exposureMs = v;
        updateSummaries();
    });
    auto updateAe = [this] {
        AutoExposureSettings ae = m_engine->autoExposure();
        ae.enabled = m_autoExposure->isChecked();
        ae.target = m_aeTarget->value() / 100.0;
        ae.allowGain = m_aeGain->isChecked();
        m_engine->setAutoExposure(ae);
        auto &S2 = AppSettings::instance();
        S2.autoExposure = ae.enabled;
        S2.aeTarget = ae.target;
        updateEnabled();
        updateSummaries();
    };
    connect(m_autoExposure, &QCheckBox::toggled, this, updateAe);
    connect(m_aeGain, &QCheckBox::toggled, this, updateAe);
    connect(m_aeTarget, &SliderSpin::valueChanged, this, updateAe);
    connect(m_aeOnce, &QPushButton::clicked, this, [this, updateAe] {
        updateAe();
        m_engine->requestAutoExposureOnce();
    });
    connect(m_gain, &SliderSpin::valueChanged, this, [this](double v) {
        m_engine->cancelAutoExposureOnce(); // as for exposure: the user's value wins
        if (m_engine->camera())
            m_engine->camera()->setGain(v);
        AppSettings::instance().gain = v;
        updateSummaries();
    });
    connect(m_hqPreview, &QCheckBox::toggled, this, [this](bool on) { m_engine->setPreviewQuality(on); });
    connect(flipH, &QPushButton::toggled, this, [this](bool on) {
        auto c = m_engine->colorSettings();
        c.flipHorizontal = on;
        m_engine->setColorSettings(c);
        AppSettings::instance().color = c;
        emit orientationChanged();
    });
    connect(flipV, &QPushButton::toggled, this, [this](bool on) {
        auto c = m_engine->colorSettings();
        c.flipVertical = on;
        m_engine->setColorSettings(c);
        AppSettings::instance().color = c;
        emit orientationChanged();
    });
    connect(rot, &QPushButton::clicked, this, [this] {
        auto c = m_engine->colorSettings();
        c.rotation = (c.rotation + 90) % 360;
        m_engine->setColorSettings(c);
        AppSettings::instance().color = c;
        emit orientationChanged();
        emit message(tr("Rotation %1°").arg(c.rotation), 2000);
    });
    connect(m_engine, &AcquisitionEngine::exposureChanged, this, &CameraPanel::setExposureDisplay);
    connect(m_engine, &AcquisitionEngine::liveStateChanged, this, [this](bool live) {
        QSignalBlocker b(m_live);
        m_live->setChecked(live);
        m_live->setText(live ? tr("Stop") : tr("Live"));
        m_live->setIcon(icon(live ? Icon::Stop : Icon::Play, live ? QColor(Qt::white) : theme().text, 15));
        updateEnabled();
    });
    updateAe();
    updateEnabled();
}

// Short lines for the collapsed section headers, so the panel still says what
// the camera is doing when everything is folded away.
void CameraPanel::updateSummaries()
{
    Camera *cam = m_engine->camera();
    if (m_deviceSection)
        m_deviceSection->setSummary(cam ? QString::fromStdString(cam->info().name) : tr("not connected"));
    if (m_exposureSection) {
        if (!cam) {
            m_exposureSection->setSummary(QString());
        } else if (m_autoExposure->isChecked()) {
            m_exposureSection->setSummary(tr("auto"));
        } else {
            const double ms = m_exposure->value();
            const QString t = ms >= 1000 ? tr("%1 s").arg(ms / 1000, 0, 'g', 3) : tr("%1 ms").arg(ms, 0, 'g', 3);
            const double g = m_gain->value();
            m_exposureSection->setSummary(g > 1.005 ? tr("%1 · %2×").arg(t).arg(g, 0, 'f', 1) : t);
        }
    }
}

void CameraPanel::setStatus(const QString &text, const char *role)
{
    m_status->setText(text);
    m_status->setObjectName(QString::fromLatin1(role));
    // an object name change needs the style re-evaluated
    m_status->style()->unpolish(m_status);
    m_status->style()->polish(m_status);
    m_status->setVisible(!text.isEmpty());
}

void CameraPanel::refreshCameras()
{
    const QString current = m_cameraCombo->currentData().toString();
    auto found = m_engine->enumerateCameras();
    // unchanged device list: keep the combo untouched (an open popup or the
    // user's selection must not be reset by periodic refreshes)
    if (found.size() == m_cameras.size()
        && std::equal(found.begin(), found.end(), m_cameras.begin(),
                      [](const CameraInfo &a, const CameraInfo &b) { return a.id == b.id; })
        && m_cameraCombo->count() == int(found.size()))
        return;
    m_cameras = std::move(found);
    m_cameraCombo->clear();
    for (const auto &c : m_cameras)
        m_cameraCombo->addItem(QString::fromStdString(c.name), QString::fromStdString(c.id));
    int idx = m_cameraCombo->findData(current);
    if (idx < 0)
        idx = savedCameraIndex();
    if (idx >= 0)
        m_cameraCombo->setCurrentIndex(idx);
    updateEnabled();
}

int CameraPanel::savedCameraIndex() const
{
    const QString saved = AppSettings::instance().lastCameraId;
    const int idx = m_cameraCombo->findData(saved);
    if (idx >= 0 || saved.isEmpty())
        return idx;
    // The id format can change between versions (1.1.1 on macOS and Linux used
    // the bus address, which also changes on a replug); the serial after '#'
    // still names the same camera.
    const int hash = saved.lastIndexOf(QLatin1Char('#'));
    if (hash < 0)
        return -1;
    const std::string serial = saved.mid(hash + 1).toStdString();
    for (size_t i = 0; i < m_cameras.size(); ++i)
        if (!serial.empty() && m_cameras[i].serial == serial)
            return int(i);
    return -1;
}

void CameraPanel::autoConnect()
{
    refreshCameras();
    // prefer the last used camera, otherwise the first real (non simulator) camera
    int idx = savedCameraIndex();
    if (idx < 0)
        for (int i = 0; i < int(m_cameras.size()); ++i)
            if (m_cameras[size_t(i)].backend == "Leica USB") {
                idx = i;
                break;
            }
    if (idx >= 0 && m_cameras[size_t(idx)].backend != "Simulator") {
        if (connectCamera(idx)) {
            QString err;
            m_engine->startLive(err);
        }
    }
}

bool CameraPanel::connectCamera(int index)
{
    if (index < 0 || index >= int(m_cameras.size()))
        return false;
    QString err;
    emit message(tr("Connecting to %1…").arg(QString::fromStdString(m_cameras[size_t(index)].name)), 0);
    if (!m_engine->openCamera(m_cameras[size_t(index)], err)) {
        // The backend's message already says what went wrong and usually what to
        // do; only add the driver hint where there is a driver to install, and
        // do not glue a second full stop onto a sentence that has one.
        QString text = tr("Cannot open camera: %1").arg(err);
        if (!text.endsWith(QLatin1Char('.')))
            text += QLatin1Char('.');
        if (cameraAccessSetupAvailable())
            text += QLatin1Char(' ')
                    + tr("If it stays unavailable, unplug the camera for 5 seconds and plug it in again, or use "
                         "Tools → %1")
                          .arg(cameraAccessSetupLabel().remove(QLatin1Char('&')));
        emit message(text, 15000);
        m_info->clear();
        setStatus(tr("Could not connect"), "StatusError");
        m_info->setText(err);
        updateEnabled();
        return false;
    }
    // the list must show the open camera, also when connected by the automatic reconnect
    m_cameraCombo->setCurrentIndex(index);
    auto &S = AppSettings::instance();
    S.lastCameraId = QString::fromStdString(m_cameras[size_t(index)].id);
    Camera *cam = m_engine->camera();
    const auto res = cam->resolutions();
    if (S.resolutionIndex >= 0 && S.resolutionIndex < int(res.size()))
        cam->setResolutionIndex(S.resolutionIndex);
    cam->setExposure(S.exposureMs);
    cam->setGain(S.gain);
    syncFromCamera();
    setStatus(tr("Connected"), "StatusOk");
    emit message(tr("Connected: %1").arg(QString::fromStdString(m_cameras[size_t(index)].name)), 4000);
    emit cameraChanged();
    return true;
}

void CameraPanel::syncFromCamera()
{
    Camera *cam = m_engine->camera();
    m_resolution->clear();
    if (!cam) {
        m_info->clear();
        m_canSetExposure = m_canSetGain = true;
        setStatus(tr("Not connected"), "Hint");
        updateEnabled();
        return;
    }
    for (const auto &r : cam->resolutions())
        m_resolution->addItem(QString::fromStdString(r.label));
    m_resolution->setCurrentIndex(cam->resolutionIndex());
    m_canSetExposure = cam->canSetExposure();
    m_canSetGain = cam->canSetGain();
    const Range er = cam->exposureRange();
    m_exposure->setRange(er.min, std::min(er.max, 60000.0));
    m_exposure->setValue(cam->exposure());
    const Range gr = cam->gainRange();
    m_gain->setRange(gr.min, std::max(gr.min + 0.01, gr.max));
    m_gain->setValue(cam->gain());
    // A camera without manual control (a UVC camera on macOS, for instance)
    // must not offer sliders and auto exposure that cannot do anything.
    const QString noManual = tr("This camera controls its own exposure; DM Imaging cannot set it.");
    m_exposure->setToolTip(m_canSetExposure ? QString() : noManual);
    m_gain->setToolTip(m_canSetGain ? tr("Amplifies the signal but also the noise. Prefer a longer exposure; keep the "
                                         "gain at 1×.")
                                    : noManual);
    QStringList lines;
    for (const auto &[k, v] : cam->details())
        lines << QStringLiteral("%1: %2").arg(QString::fromStdString(k), QString::fromStdString(v));
    if (lines.isEmpty())
        lines << QString::fromStdString(cam->info().backend);
    m_info->setText(lines.join(QLatin1Char('\n')));
    buildAdvanced();
    updateSummaries();
    updateEnabled();
}

void CameraPanel::buildAdvanced()
{
    QLayoutItem *it;
    while ((it = m_advanced->contentLayout()->takeAt(0))) {
        delete it->widget();
        delete it;
    }
    Camera *cam = m_engine->camera();
    if (!cam)
        return;
    auto *w = new QWidget(m_advanced);
    m_advancedForm = new QFormLayout(w);
    m_advancedForm->setContentsMargins(0, 0, 0, 0);
    for (const auto &p : cam->properties()) {
        auto *spin = new QDoubleSpinBox(w);
        spin->setRange(p.min, p.max);
        spin->setSingleStep(p.step);
        spin->setDecimals(p.step < 1 ? 2 : 0);
        spin->setValue(p.value);
        spin->setReadOnly(p.readOnly);
        spin->setKeyboardTracking(false);
        const std::string key = p.key;
        connect(spin, &QDoubleSpinBox::valueChanged, this, [this, key](double v) {
            if (m_engine->camera())
                m_engine->camera()->setProperty(key, v);
        });
        m_advancedForm->addRow(QString::fromStdString(p.label), spin);
    }
    if (m_advancedForm->rowCount() == 0)
        m_advancedForm->addRow(new QLabel(tr("No additional settings"), w));
    m_advanced->contentLayout()->addWidget(w);
}

void CameraPanel::setExposureDisplay(double ms, double gain)
{
    // The signal is queued from the processing thread; a manual change may have been made since. The camera has
    // the last word. (was: the signal's values, which could put the slider and the saved exposure back to an auto
    // exposure step while the camera kept the manual value)
    // Not during a capture: an HDR bracket sets temporary exposures, and those must not reach the slider or the
    // saved setting; the signal's own values are used then.
    if (Camera *cam = m_engine->camera(); cam && cam->isOpen() && !m_engine->isBusy()) {
        ms = cam->exposure();
        gain = cam->gain();
    }
    m_exposure->setValue(ms);
    m_gain->setValue(gain);
    AppSettings::instance().exposureMs = ms;
    AppSettings::instance().gain = gain;
    updateSummaries();
}

void CameraPanel::onConnectClicked()
{
    if (m_engine->camera()) {
        m_engine->closeCamera();
        syncFromCamera();
        emit cameraChanged();
        emit message(tr("Camera disconnected"), 3000);
        updateEnabled();
        return;
    }
    if (connectCamera(m_cameraCombo->currentIndex())) {
        QString err;
        if (!m_engine->startLive(err))
            emit message(tr("Cannot start live image: %1").arg(err), 8000);
    }
}

void CameraPanel::onLiveToggled(bool on)
{
    if (on) {
        if (!m_engine->camera() && !connectCamera(m_cameraCombo->currentIndex())) {
            QSignalBlocker b(m_live);
            m_live->setChecked(false);
            return;
        }
        QString err;
        if (!m_engine->startLive(err)) {
            emit message(tr("Cannot start live image: %1").arg(err), 8000);
            QSignalBlocker b(m_live);
            m_live->setChecked(false);
        }
    } else {
        m_engine->stopLive();
    }
    updateEnabled();
}

void CameraPanel::setBusy(bool busy)
{
    m_busy = busy;
    updateEnabled();
}

void CameraPanel::updateEnabled()
{
    const bool open = m_engine->camera() != nullptr;
    // Exposure / gain must not change while a capture collects its frames or
    // shots, and a control the camera cannot act on is never offered (the
    // capabilities are read in syncFromCamera()). This is the one place that
    // decides, so a busy -> idle change cannot re-enable what the camera lacks.
    const bool autoOn = m_autoExposure->isChecked();
    for (SliderSpin *w : {m_exposure, m_gain, m_aeTarget})
        w->setEnabled(!m_busy);
    m_exposure->setEnabledControls(m_canSetExposure && !autoOn);
    m_gain->setEnabledControls(m_canSetGain && !(autoOn && m_aeGain->isChecked()));
    m_aeTarget->setEnabledControls(m_canSetExposure && autoOn);
    m_autoExposure->setEnabled(!m_busy && m_canSetExposure);
    m_aeOnce->setEnabled(!m_busy && m_canSetExposure);
    m_aeGain->setEnabled(!m_busy && m_canSetExposure && m_canSetGain);
    if (m_busy) {
        m_connect->setEnabled(false);
        m_live->setEnabled(false);
        m_resolution->setEnabled(false);
        m_cameraCombo->setEnabled(false);
        return;
    }
    m_connect->setText(open ? tr("Disconnect") : tr("Connect"));
    m_cameraCombo->setEnabled(!open);
    m_connect->setEnabled(open || m_cameraCombo->count() > 0);
    m_live->setEnabled(open || m_cameraCombo->count() > 0);
    m_freeze->setEnabled(open);
    m_resolution->setEnabled(open);
}

} // namespace lm
