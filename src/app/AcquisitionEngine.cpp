#include "AcquisitionEngine.h"

#include "imaging/Debayer.h"
#include "imaging/Hdr.h"
#include "imaging/PixelShift.h"

#include <QDeadlineTimer>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace lm {

namespace {

// A frame rate from the time since the previous frame. The interval is averaged
// and then inverted: averaging 1/dt instead is biased upwards whenever frames
// arrive unevenly (USB delivers them in bursts) - two frames 1 ms apart and a
// 65 ms gap average to ~500 fps for a camera running at 30.
double updateRate(double &interval, double dt)
{
    interval = interval == 0 ? dt : 0.9 * interval + 0.1 * dt;
    return 1.0 / interval;
}
using Clock = std::chrono::steady_clock;

double secondsSince(Clock::time_point t)
{
    return std::chrono::duration<double>(Clock::now() - t).count();
}

// Averages several raw frames of identical geometry into one 16-bit frame
// (gaining up to log2(n)/2 bits of precision).
RawFramePtr averageRawFrames(const std::deque<RawFramePtr> &frames)
{
    if (frames.empty())
        return nullptr;
    if (frames.size() == 1)
        return frames.front();
    const RawFrame &f0 = *frames.front();
    const bool wide = is16Bit(f0.format);
    const int spp = bytesPerPixel(f0.format) / (wide ? 2 : 1); // samples per pixel
    const size_t rowSamples = size_t(f0.width) * spp;
    // NV12 carries a half-height interleaved chroma plane (width bytes per row)
    // after the luma plane; it is averaged like the luma rows
    const int rows = f0.format == PixelFormat::NV12 ? f0.height + (f0.height + 1) / 2 : f0.height;
    const size_t samples = rowSamples * rows;
    // rows are `stride` bytes apart; the last one only needs its pixels
    const auto complete = [&](const RawFrame &f) {
        return f.height > 0 && f.data.size() >= size_t(f.stride) * (rows - 1) + rowSamples * (wide ? 2 : 1);
    };
    if (!complete(f0))
        return frames.front();
    std::vector<uint32_t> acc(samples, 0);
    int n = 0;
    for (const auto &f : frames) {
        if (!f || f->width != f0.width || f->height != f0.height || f->format != f0.format)
            continue;
        if (!complete(*f))
            continue;
        for (int y = 0; y < rows; ++y) {
            const uint8_t *row = f->data.data() + size_t(y) * f->stride;
            uint32_t *a = acc.data() + size_t(y) * rowSamples;
            if (wide) {
                const uint16_t *r16 = reinterpret_cast<const uint16_t *>(row);
                for (size_t i = 0; i < rowSamples; ++i)
                    a[i] += r16[i];
            } else {
                for (size_t i = 0; i < rowSamples; ++i)
                    a[i] += row[i];
            }
        }
        ++n;
    }
    auto out = std::make_shared<RawFrame>(f0);
    // promote to 16 bit to keep the extra precision
    const PixelFormat fmt = widenedTo16(f0.format);
    if (f0.format == PixelFormat::BGR8 || f0.format == PixelFormat::BGRA8 || f0.format == PixelFormat::YUYV
        || f0.format == PixelFormat::NV12) {
        // packed formats that we do not promote: plain average in place, keeping
        // f0's row stride (which may exceed the packed row, e.g. V4L2 bytesperline)
        for (int y = 0; y < rows; ++y) {
            uint8_t *o = out->data.data() + size_t(y) * out->stride;
            const uint32_t *a = acc.data() + size_t(y) * rowSamples;
            for (size_t i = 0; i < rowSamples; ++i)
                o[i] = uint8_t((a[i] + n / 2) / n);
        }
        return out;
    }
    const int inBits = f0.bitDepth;
    const int outBits = std::min(16, inBits + 4);
    const double scale = double((1 << outBits) - 1) / ((1 << inBits) - 1) / n;
    out->format = fmt;
    out->bitDepth = outBits;
    out->stride = f0.width * spp * 2;
    out->data.assign(size_t(out->stride) * f0.height, 0);
    uint16_t *o = reinterpret_cast<uint16_t *>(out->data.data());
    for (size_t i = 0; i < samples; ++i)
        o[i] = uint16_t(std::min(65535.0, acc[i] * scale + 0.5));
    return out;
}

// Colour, geometry, tone curve and sharpening of a capture whose res.linear is
// set (sharpenScale: output pixels per sensor pixel, for pixel shift).
void renderCapture(CaptureResult &res, const ColorPipeline &pipe, int sharpenScale = 1)
{
    pipe.applyLinear(res.linear);
    const auto &cs = pipe.settings();
    res.linear = applyGeometry(res.linear, cs.flipHorizontal, cs.flipVertical, cs.rotation);
    res.rendered16 = pipe.toDisplay16(res.linear);
    unsharpMask(res.rendered16, cs.sharpenAmount, cs.sharpenRadius * sharpenScale);
    res.rendered8 = pipe.toDisplay8(res.linear);
    unsharpMask(res.rendered8, cs.sharpenAmount, cs.sharpenRadius * sharpenScale);
}
} // namespace

AcquisitionEngine::AcquisitionEngine(QObject *parent) : QObject(parent)
{
    qRegisterMetaType<lm::LiveStats>();
    qRegisterMetaType<lm::MosaicBuilder::Status>();
    qRegisterMetaType<std::shared_ptr<lm::CaptureResult>>();
    qRegisterMetaType<std::shared_ptr<lm::ShadingCorrection>>();
    m_backends = createBackends();
    m_pipeline = std::make_shared<ColorPipeline>();
    m_running = true;
    m_worker = std::thread([this] { processingLoop(); });
}

AcquisitionEngine::~AcquisitionEngine()
{
    // camera first: once it is closed no frame can start another capture job,
    // so the wait below really is for the last one
    closeCamera();
    waitForJobs();
    m_running = false;
    m_frameCond.wakeAll();
    if (m_worker.joinable())
        m_worker.join();
}

std::vector<CameraInfo> AcquisitionEngine::enumerateCameras()
{
    std::vector<CameraInfo> all;
    for (auto &b : m_backends) {
        auto list = b->enumerate();
        all.insert(all.end(), list.begin(), list.end());
    }
    return all;
}

bool AcquisitionEngine::openCamera(const CameraInfo &info, QString &error)
{
    closeCamera();
    for (auto &b : m_backends) {
        if (b->name() != info.backend)
            continue;
        auto cam = b->create(info);
        if (!cam)
            continue;
        std::string err;
        if (!cam->open(err)) {
            error = QString::fromStdString(err);
            return false;
        }
        cam->setFrameCallback([this](RawFramePtr f) { onRawFrame(std::move(f)); });
        // Always queued, also when the camera reports from the GUI thread (a failed
        // format change): the handler closes the camera, which must not happen
        // inside the camera call that is reporting.
        cam->setErrorCallback([this](const std::string &e) {
            const QString message = QString::fromStdString(e);
            QMetaObject::invokeMethod(this, [this, message] { emit cameraError(message); }, Qt::QueuedConnection);
        });
        {
            QMutexLocker l(&m_mutex);
            m_cameraMatrix = cam->colorMatrix();
            m_camera = std::shared_ptr<Camera>(std::move(cam));
        }
        setColorSettings(colorSettings()); // rebuild the pipeline with this camera's colour matrix
        return true;
    }
    error = tr("No backend for camera %1").arg(QString::fromStdString(info.name));
    return false;
}

std::shared_ptr<Camera> AcquisitionEngine::cameraRef() const
{
    QMutexLocker l(&m_mutex);
    return m_camera;
}

void AcquisitionEngine::waitForJobs()
{
    m_jobs.waitForDone();
}

void AcquisitionEngine::cancelPendingCapture(const QString &reason)
{
    bool cancelled = false;
    {
        QMutexLocker l(&m_mutex);
        if (m_captureWanted > 0) {
            m_captureWanted = 0;
            m_captureQueue.clear();
            cancelled = true;
        }
    }
    if (cancelled)
        emit captureFailed(reason);
}

void AcquisitionEngine::closeCamera()
{
    std::shared_ptr<Camera> cam;
    {
        QMutexLocker l(&m_mutex);
        cam = std::move(m_camera); // worker threads may still hold a reference
        m_camera.reset();
        m_pending.reset();
        m_grabCond.wakeAll(); // an HDR capture waiting for frames sees the camera gone
    }
    cancelPendingCapture(tr("The camera was disconnected"));
    if (cam) {
        cam->stopStreaming();
        cam->setFrameCallback(nullptr);
        cam->close();
        emit liveStateChanged(false);
    }
}

bool AcquisitionEngine::isLive() const
{
    return m_camera && m_camera->isStreaming();
}

bool AcquisitionEngine::startLive(QString &error)
{
    if (!m_camera) {
        error = tr("No camera open");
        return false;
    }
    std::string err;
    if (!m_camera->startStreaming(err)) {
        error = QString::fromStdString(err);
        return false;
    }
    m_lastFrameTime = Clock::time_point{};
    emit liveStateChanged(true);
    return true;
}

void AcquisitionEngine::stopLive()
{
    if (m_camera)
        m_camera->stopStreaming();
    cancelPendingCapture(tr("The live image was stopped"));
    emit liveStateChanged(false);
}

void AcquisitionEngine::setColorSettings(const ColorSettings &settings)
{
    ColorSettings s = settings;
    {
        QMutexLocker l(&m_mutex);
        s.cameraMatrix = m_cameraMatrix; // the camera's calibration, not user editable
    }
    auto p = std::make_shared<ColorPipeline>();
    p->update(s);
    QMutexLocker l(&m_mutex);
    m_color = s;
    if (m_shadingEnabled)
        p->setShading(m_shading);
    m_pipeline = p;
}

ColorSettings AcquisitionEngine::colorSettings() const
{
    QMutexLocker l(&m_mutex);
    return m_color;
}

void AcquisitionEngine::setLiveDab(bool on, const StainOptions &opt)
{
    {
        QMutexLocker l(&m_mutex);
        m_liveDabOptions = opt;
    }
    m_liveDab = on;
}

void AcquisitionEngine::setShading(std::shared_ptr<const ShadingCorrection> sc)
{
    {
        QMutexLocker l(&m_mutex);
        m_shading = std::move(sc);
    }
    setColorSettings(colorSettings());
}

std::shared_ptr<const ShadingCorrection> AcquisitionEngine::shading() const
{
    QMutexLocker l(&m_mutex);
    return m_shading;
}

void AcquisitionEngine::setShadingEnabled(bool on)
{
    m_shadingEnabled = on;
    setColorSettings(colorSettings());
}

void AcquisitionEngine::setAutoExposure(const AutoExposureSettings &s)
{
    QMutexLocker l(&m_mutex);
    m_ae = s;
}

AutoExposureSettings AcquisitionEngine::autoExposure() const
{
    QMutexLocker l(&m_mutex);
    return m_ae;
}

void AcquisitionEngine::requestWhiteBalance(Rect region)
{
    QMutexLocker l(&m_mutex);
    m_wbRegion = region;
    m_wbRequest = true;
}

void AcquisitionEngine::requestBlackBalance()
{
    m_blackRequest = true;
}

void AcquisitionEngine::requestShadingReference(int frames)
{
    QMutexLocker l(&m_mutex);
    m_shadingFrames.clear();
    m_shadingFramesWanted = std::max(1, frames);
}

void AcquisitionEngine::requestAutoExposureOnce()
{
    m_aeOnce = true;
}

void AcquisitionEngine::cancelAutoExposureOnce()
{
    // under the lock: an auto exposure step in progress finishes first, so the manual value that the caller sets
    // next is the last one written
    QMutexLocker l(&m_exposureLock);
    m_aeOnce = false;
}

void AcquisitionEngine::requestAutoLevels()
{
    m_levelsRequest = true;
}

void AcquisitionEngine::setLiveMode(LiveMode m)
{
    if (m == LiveMode::Multifocus)
        m_stacker.reset();
    if (m == LiveMode::Mosaic)
        m_mosaic.reset();
    m_mode = m;
}

RawFramePtr AcquisitionEngine::lastRaw() const
{
    QMutexLocker l(&m_mutex);
    return m_last;
}

void AcquisitionEngine::capture(int averageFrames)
{
    QMutexLocker l(&m_mutex);
    if (!m_camera || !m_camera->isStreaming()) {
        l.unlock();
        emit captureFailed(tr("The camera is not streaming. Start the live image first."));
        return;
    }
    m_captureQueue.clear();
    m_captureAverage = std::clamp(averageFrames, 1, 64);
    // skip one frame so the capture starts with a fresh exposure
    m_captureWanted = m_captureAverage + 1;
}

void AcquisitionEngine::onRawFrame(RawFramePtr f)
{
    if (!f || f->empty())
        return;
    const auto now = Clock::now();
    const auto last = m_lastFrameTime.exchange(now);
    if (last.time_since_epoch().count() != 0) {
        // only this thread writes the interval; m_fps is read elsewhere
        const double dt = std::chrono::duration<double>(now - last).count();
        if (dt > 0)
            m_fps = updateRate(m_frameInterval, dt);
    } else {
        m_frameInterval = 0; // the first frame since live started: average afresh
    }
    ++m_received;

    std::deque<RawFramePtr> captureFrames;
    std::shared_ptr<const ColorPipeline> pipeline;
    {
        QMutexLocker l(&m_mutex);
        if (m_captureWanted > 0) {
            if (m_captureWanted <= m_captureAverage)
                m_captureQueue.push_back(f);
            if (--m_captureWanted == 0) {
                captureFrames.swap(m_captureQueue);
                pipeline = m_pipeline;
            }
        }
        if (m_grabWanted > 0) {
            // frames still exposed with the previous setting are skipped; cameras
            // that report the real exposure are matched on it
            const bool match = f->exposureMs <= 0 || std::abs(f->exposureMs - m_grabExposureMs) <= 0.02 * m_grabExposureMs + 0.02;
            if (m_grabSkip > 0)
                --m_grabSkip;
            else if (match) {
                m_grabbed.push_back(f);
                if (--m_grabWanted == 0)
                    m_grabCond.wakeAll();
            }
        }
        if (m_pending)
            ++m_dropped;
        m_pending = f;
    }
    m_frameCond.wakeOne();

    if (!captureFrames.empty()) {
        // full quality processing off the camera thread
        m_jobs.start([this, captureFrames = std::move(captureFrames), pipeline] {
            try {
                auto raw = averageRawFrames(captureFrames);
                auto res = std::make_shared<CaptureResult>();
                res->averagedFrames = int(captureFrames.size());
                res->exposureMs = raw->exposureMs;
                res->gain = raw->gain;
                res->kind = "single";
                res->linear = toLinearRGB(*raw, DemosaicMethod::MalvarHeCutler);
                renderCapture(*res, *pipeline);
                emit captureFinished(res);
            } catch (const std::exception &e) {
                emit captureFailed(QString::fromUtf8(e.what()));
            }
        });
    }
}

void AcquisitionEngine::runAutoExposure(const RawFrame &raw, Camera *cam)
{
    AutoExposureSettings ae;
    {
        QMutexLocker l(&m_mutex);
        ae = m_ae;
    }
    const bool once = m_aeOnce;
    if ((!ae.enabled && !once) || !cam || !cam->isOpen())
        return;
    // never change the exposure while a capture collects frames (averaging) or shots
    if (m_busy)
        return;
    {
        QMutexLocker l(&m_mutex);
        if (m_captureWanted > 0)
            return;
    }
    // wait until frames reflect the last change
    if (secondsSince(m_lastAeChange) < 0.15)
        return;
    QMutexLocker exposureLock(&m_exposureLock);
    if (m_busy) // a capture started since the check above
        return;
    if (once && !ae.enabled && !m_aeOnce) // "Once" was cancelled by a manual change since the check above
        return;
    const double current = cam->exposure();
    if (raw.exposureMs > 0 && std::abs(raw.exposureMs - current) > std::max(0.01, current * 0.02))
        return;
    const ExposureStats st = exposureStats(raw);
    const double level = std::max(st.percentile99, 1e-3);
    double factor = ae.target / level;
    // Clipped pixels hide how far over the image is: the more of it is white,
    // the further down, instead of halving step after step.
    if (st.saturatedFraction > 0.02)
        factor = std::min(factor, st.saturatedFraction > 0.6 ? 0.2 : st.saturatedFraction > 0.2 ? 0.33 : 0.5);
    if (std::abs(factor - 1.0) < 0.04) {
        m_aePendingUp = 0;
        m_aeOnce = false;
        return;
    }
    // A large increase waits for a second frame that agrees: while the turret
    // turns to another objective the image goes dark for a moment, and chasing
    // that sent the exposure to its maximum before coming all the way back.
    // Up is at most 3x a step; the exposure an objective remembers (restored
    // when it is chosen) is normally within that.
    if (factor > 1.5) {
        if (++m_aePendingUp < 2) {
            m_lastAeChange = Clock::now(); // look again at the next settled frame
            return;
        }
        factor = std::min(factor, 3.0);
    } else {
        m_aePendingUp = 0;
    }
    factor = std::clamp(factor, 0.2, 3.0);
    const Range r = cam->exposureRange();
    double target = std::clamp(current * factor, r.min, std::min(r.max, ae.maxExposureMs));
    const double gainBefore = cam->gain();
    double gain = gainBefore;
    if (ae.allowGain) {
        // push gain up only once exposure is at its limit; bring it down first
        if (factor > 1.0 && target >= std::min(r.max, ae.maxExposureMs) - 1e-6) {
            const Range gr = cam->gainRange();
            gain = std::clamp(gain * factor * current / std::max(target, 1e-6), gr.min, gr.max);
            cam->setGain(gain);
        } else if (factor < 1.0 && gain > 1.0) {
            const Range gr = cam->gainRange();
            gain = std::clamp(gain * factor, gr.min, gr.max);
            cam->setGain(gain);
            target = current;
        }
    }
    if (std::abs(target - current) > 1e-6)
        cam->setExposure(target);
    // Nothing moved, read back from the camera: exposure and gain are at their limit, or the camera rounded the
    // request back to its current step (Media Foundation uses whole log2 steps). "Once" is done.
    // (was: m_aeOnce was cleared only within 4 % of the target, so it could stay on for good, re-emit
    // exposureChanged every 150 ms and override later manual changes)
    if (std::abs(cam->exposure() - current) <= 1e-6 && std::abs(cam->gain() - gainBefore) <= 1e-9)
        m_aeOnce = false;
    m_aePendingUp = 0;
    m_lastAeChange = Clock::now();
    emit exposureChanged(cam->exposure(), cam->gain());
}

QImage AcquisitionEngine::toQImage(const Image8 &img, bool clipping, const Image16 *linear)
{
    QImage q(img.width, img.height, QImage::Format_RGB888);
    for (int y = 0; y < img.height; ++y) {
        uchar *d = q.scanLine(y);
        std::memcpy(d, img.row(y), size_t(img.width) * 3);
        if (clipping && linear && linear->width == img.width && linear->height == img.height) {
            const uint16_t *l = linear->row(y);
            for (int x = 0; x < img.width; ++x) {
                const uint16_t r = l[x * 3], g = l[x * 3 + 1], b = l[x * 3 + 2];
                if (r >= 65000 || g >= 65000 || b >= 65000) {
                    d[x * 3] = 255; d[x * 3 + 1] = 0; d[x * 3 + 2] = 0;
                } else if (r < 200 && g < 200 && b < 200) {
                    d[x * 3] = 0; d[x * 3 + 1] = 64; d[x * 3 + 2] = 255;
                }
            }
        }
    }
    return q;
}

void AcquisitionEngine::processingLoop()
{
    while (m_running) {
        RawFramePtr raw;
        {
            QMutexLocker l(&m_mutex);
            if (!m_pending)
                m_frameCond.wait(&m_mutex, 100);
            raw = std::move(m_pending);
            m_pending.reset();
            if (raw)
                m_last = raw;
        }
        if (!raw)
            continue;
        try {
            runAutoExposure(*raw, cameraRef().get());

            std::shared_ptr<const ColorPipeline> pipeline;
            Rect focusRegion, wbRegion;
            {
                QMutexLocker l(&m_mutex);
                pipeline = m_pipeline;
                focusRegion = m_focusRegion;
                wbRegion = m_wbRegion;
            }
            const auto &cs = pipeline->settings();
            const bool hq = m_previewHighQuality;

            // --- fast live path: fused demosaic + colour + tone into a display buffer
            const bool requests = m_wbRequest || m_blackRequest || m_levelsRequest || m_shadingFramesWanted > 0;
            const bool fastFormat = raw->format != PixelFormat::YUYV && raw->format != PixelFormat::NV12;
            if (m_mode == LiveMode::Normal && !requests && !hq && fastFormat) {
                if (m_frozen)
                    continue;
                // UI still busy with the previous image: skip (unless it seems stuck)
                if (m_uiBusy && secondsSince(m_uiBusySince) < 0.5)
                    continue;
                // live image not visible: refresh about once a second (keeps statistics current)
                if (!m_previewVisible && m_lastDisplayTime.time_since_epoch().count() != 0
                    && secondsSince(m_lastDisplayTime) < 1.0)
                    continue;
                static const bool profile = qEnvironmentVariableIsSet("DMI_PROFILE");
                const auto tp0 = Clock::now();
                const bool half = m_previewHalf && isBayer(raw->format);
                int w, h;
                ColorPipeline::previewSize(*raw, cs.rotation, w, h, half);
                QImage q(w, h, QImage::Format_RGB32);
                if (half)
                    pipeline->renderPreviewHalf32(*raw, reinterpret_cast<uint32_t *>(q.bits()), int(q.bytesPerLine() / 4),
                                                  m_showClipping);
                else
                    pipeline->renderPreview32(*raw, reinterpret_cast<uint32_t *>(q.bits()), int(q.bytesPerLine() / 4),
                                              m_showClipping);
                const auto tp1 = Clock::now();
                if (cs.sharpenAmount > 0.0)
                    unsharpMask32(reinterpret_cast<uint32_t *>(q.bits()), w, h, int(q.bytesPerLine() / 4),
                                  cs.sharpenAmount, cs.sharpenRadius);
                const auto tp2 = Clock::now();
                LiveStats st;
                st.width = raw->width;
                st.height = raw->height;
                st.frames = m_received;
                st.dropped = m_dropped;
                st.fps = m_fps;
                st.displayScale = half ? 0.5 : 1.0;
                const ExposureStats es = exposureStats(*raw, 16);
                st.meanLevel = es.meanLevel;
                st.saturated = es.saturatedFraction;
                st.histogram = computeHistogram32(reinterpret_cast<const uint32_t *>(q.constBits()), w, h,
                                                  int(q.bytesPerLine() / 4), 3);
                const bool identityGeometry = !cs.flipHorizontal && !cs.flipVertical && cs.rotation % 360 == 0;
                st.focus = focusMeasureRaw(*raw, identityGeometry ? focusRegion : Rect{});
                if (m_liveDab) {
                    // colour deconvolution of a reduced copy of the displayed image, ~4 times a second
                    if (m_dabOverlay.size() != q.size() || secondsSince(m_lastDab) > 0.25) {
                        StainOptions so;
                        {
                            QMutexLocker l(&m_mutex);
                            so = m_liveDabOptions;
                        }
                        so.umPerPixel = 0;
                        const int f = std::max(1, w / 480);
                        const int sw = w / f, sh = h / f;
                        Image16 small(sw, sh);
                        for (int y = 0; y < sh; ++y) {
                            uint16_t *d = small.row(y);
                            for (int x = 0; x < sw; ++x) {
                                int r = 0, g = 0, b = 0;
                                for (int j = 0; j < f; ++j) {
                                    const QRgb *s = reinterpret_cast<const QRgb *>(q.constScanLine(y * f + j)) + x * f;
                                    for (int i = 0; i < f; ++i) {
                                        r += qRed(s[i]);
                                        g += qGreen(s[i]);
                                        b += qBlue(s[i]);
                                    }
                                }
                                const int n = f * f;
                                d[x * 3 + 0] = uint16_t(r * 257 / n);
                                d[x * 3 + 1] = uint16_t(g * 257 / n);
                                d[x * 3 + 2] = uint16_t(b * 257 / n);
                            }
                        }
                        const StainResult sr = analyzeStains(small, so);
                        QImage mask(sw, sh, QImage::Format_ARGB32);
                        for (int y = 0; y < sh; ++y) {
                            QRgb *d = reinterpret_cast<QRgb *>(mask.scanLine(y));
                            const uint8_t *mk = sr.mask.data() + size_t(y) * size_t(sw);
                            for (int x = 0; x < sw; ++x)
                                d[x] = mk[x] == 2 ? qRgba(200, 20, 20, 120) : 0;
                        }
                        m_dabOverlay = mask.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                        m_dabPositive = sr.positiveFraction * 100;
                        m_lastDab = Clock::now();
                    }
                    st.dabOverlay = m_dabOverlay;
                    st.dabPositive = m_dabPositive;
                } else if (!m_dabOverlay.isNull()) {
                    m_dabOverlay = QImage();
                }
                const auto now = Clock::now();
                if (profile) {
                    static double a = 0, b = 0, c = 0;
                    static int n = 0;
                    a += std::chrono::duration<double, std::milli>(tp1 - tp0).count();
                    b += std::chrono::duration<double, std::milli>(tp2 - tp1).count();
                    c += std::chrono::duration<double, std::milli>(now - tp2).count();
                    if (++n == 50) {
                        qInfo("engine: %dx%d render %.2f ms, sharpen %.2f ms, stats %.2f ms", w, h, a / n, b / n, c / n);
                        a = b = c = 0;
                        n = 0;
                    }
                }
                if (m_lastDisplayTime.time_since_epoch().count() != 0) {
                    const double dt = std::chrono::duration<double>(now - m_lastDisplayTime).count();
                    if (dt > 0)
                        m_displayFps = updateRate(m_displayInterval, dt);
                }
                m_lastDisplayTime = now;
                st.displayFps = m_displayFps;
                m_uiBusy = true;
                m_uiBusySince = Clock::now();
                emit frameReady(q, st);
                continue;
            }

            Image16 lin = toLinearRGB(*raw, hq ? DemosaicMethod::MalvarHeCutler : DemosaicMethod::Bilinear);

            // --- one shot calibrations (operate on data before WB/colour) ---
            if (m_blackRequest.exchange(false)) {
                const double bl = estimateBlackLevel(lin);
                QMetaObject::invokeMethod(this, [this, bl] { emit blackLevelComputed(bl); }, Qt::QueuedConnection);
            }
            if (m_wbRequest || m_shadingFramesWanted > 0) {
                ColorSettings neutral;
                neutral.blackLevel = cs.blackLevel;
                ColorPipeline pre;
                pre.update(neutral);
                if (m_shadingEnabled)
                    pre.setShading(pipeline->shading());
                if (m_wbRequest.exchange(false)) {
                    Image16 tmp = lin;
                    pre.applyLinear(tmp);
                    // the region was picked on the displayed (rotated/flipped) image
                    tmp = applyGeometry(tmp, cs.flipHorizontal, cs.flipVertical, cs.rotation);
                    auto g = computeWhiteBalance(tmp, wbRegion);
                    QMetaObject::invokeMethod(this, [this, g] { emit whiteBalanceComputed(g[0], g[1], g[2]); },
                                              Qt::QueuedConnection);
                }
                if (m_shadingFramesWanted > 0) {
                    ColorPipeline blackOnly;
                    blackOnly.update(neutral);
                    Image16 tmp = lin;
                    blackOnly.applyLinear(tmp);
                    std::vector<Image16> frames;
                    {
                        QMutexLocker l(&m_mutex);
                        // frames of an earlier image format are useless for the reference: start again
                        if (!m_shadingFrames.empty()
                            && (m_shadingFrames.front().width != tmp.width || m_shadingFrames.front().height != tmp.height))
                            m_shadingFrames.clear();
                        m_shadingFrames.push_back(std::move(tmp));
                        if (int(m_shadingFrames.size()) >= m_shadingFramesWanted) {
                            frames.swap(m_shadingFrames);
                            m_shadingFramesWanted = 0;
                        }
                    }
                    if (!frames.empty()) {
                        Image16 avg(frames[0].width, frames[0].height);
                        std::vector<uint32_t> acc(avg.px.size(), 0);
                        // frames of another size (image format changed while collecting) are left out, and the
                        // sum is divided by the frames that went in (was: by all frames, giving a dark reference)
                        size_t used = 0;
                        for (auto &f : frames)
                            if (f.px.size() == acc.size()) {
                                ++used;
                                for (size_t i = 0; i < acc.size(); ++i)
                                    acc[i] += f.px[i];
                            }
                        for (size_t i = 0; i < acc.size(); ++i)
                            avg.px[i] = uint16_t(acc[i] / std::max<size_t>(1, used));
                        auto sc = ShadingCorrection::fromReference(avg);
                        QMetaObject::invokeMethod(this, [this, sc] { emit shadingReferenceReady(sc); },
                                                  Qt::QueuedConnection);
                    }
                }
            }

            pipeline->applyLinear(lin);
            lin = applyGeometry(lin, cs.flipHorizontal, cs.flipVertical, cs.rotation);
            if (m_levelsRequest.exchange(false)) {
                // 0.1% / 99.9% luminance percentiles of the linear image
                std::vector<uint32_t> hist(4096, 0);
                uint64_t n = 0;
                for (int y = 0; y < lin.height; y += 2) {
                    const uint16_t *p = lin.row(y);
                    for (int x = 0; x < lin.width; x += 2, p += 6) {
                        hist[(p[0] + 2u * p[1] + p[2]) >> 6]++;
                        ++n;
                    }
                }
                uint64_t acc = 0;
                int lo = 0, hi = 4095;
                for (int i = 0; i < 4096; ++i) {
                    acc += hist[i];
                    if (acc <= n / 1000)
                        lo = i;
                    if (acc < n - n / 1000)
                        hi = i;
                }
                const double bp = std::clamp(lo / 4095.0, 0.0, 0.8), wp = std::clamp((hi + 1) / 4095.0, bp + 0.05, 1.0);
                QMetaObject::invokeMethod(this, [this, bp, wp] { emit levelsComputed(bp, wp); }, Qt::QueuedConnection);
            }

            LiveStats st;
            st.width = raw->width;
            st.height = raw->height;
            st.frames = m_received;
            st.dropped = m_dropped;
            st.fps = m_fps;
            {
                const ExposureStats es = exposureStats(*raw, 8);
                st.meanLevel = es.meanLevel;
                st.saturated = es.saturatedFraction;
            }
            st.focus = focusMeasure(lin, focusRegion);

            // back-pressure as in the fast path: build a display image only when the UI has
            // taken the previous one (and about once a second while the live view is hidden);
            // frames still go into the focus stack / mosaic
            const bool uiReady = !(m_uiBusy && secondsSince(m_uiBusySince) < 0.5)
                                 && (m_previewVisible || m_lastDisplayTime.time_since_epoch().count() == 0
                                     || secondsSince(m_lastDisplayTime) >= 1.0);
            QImage display;
            const LiveMode mode = m_mode;
            if (mode == LiveMode::Multifocus) {
                const double improved = m_stacker.add(lin);
                const int n = m_stacker.frameCount();
                QMetaObject::invokeMethod(this, [this, n, improved] { emit multifocusProgress(n, improved); },
                                          Qt::QueuedConnection);
                if (!uiReady)
                    continue;
                Image16 comp = m_stacker.result();
                Image8 out = pipeline->toDisplay8(comp);
                display = toQImage(out, false, nullptr);
                st.histogram = computeHistogram(out, 4);
            } else if (mode == LiveMode::Mosaic) {
                const bool force = m_mosaicForceAdd.exchange(false);
                auto status = m_mosaic.feed(lin, force);
                QMetaObject::invokeMethod(this, [this, status] { emit mosaicStatus(status); }, Qt::QueuedConnection);
                if (!uiReady)
                    continue;
                double scale = 1.0;
                Image16 prev = m_mosaic.preview(2400, scale);
                st.displayScale = scale;
                Image8 out = pipeline->toDisplay8(prev);
                display = toQImage(out, false, nullptr);
                st.histogram = computeHistogram(out, 4);
            } else {
                if (m_frozen || !uiReady)
                    continue;
                Image8 out = pipeline->toDisplay8(lin);
                unsharpMask(out, cs.sharpenAmount, cs.sharpenRadius);
                st.histogram = computeHistogram(out, 3);
                display = toQImage(out, m_showClipping, &lin);
            }

            const auto now = Clock::now();
            if (m_lastDisplayTime.time_since_epoch().count() != 0) {
                const double dt = std::chrono::duration<double>(now - m_lastDisplayTime).count();
                if (dt > 0)
                    m_displayFps = updateRate(m_displayInterval, dt);
            }
            m_lastDisplayTime = now;
            st.displayFps = m_displayFps;
            m_uiBusy = true;
            m_uiBusySince = Clock::now();
            emit frameReady(display, st);
        } catch (const std::exception &e) {
            emit processingError(QString::fromUtf8(e.what()));
        }
    }
}

std::shared_ptr<const ColorPipeline> AcquisitionEngine::pipeline() const
{
    QMutexLocker l(&m_mutex);
    return m_pipeline;
}

void AcquisitionEngine::captureShots(int modeIndex)
{
    std::shared_ptr<Camera> cam = cameraRef();
    if (!cam) {
        emit captureFailed(tr("No camera open"));
        return;
    }
    const auto modes = cam->shotModes();
    if (modeIndex < 0 || modeIndex >= int(modes.size())) {
        emit captureFailed(tr("This camera does not support the selected capture mode"));
        return;
    }
    if (m_busy.exchange(true)) {
        emit captureFailed(tr("Another capture is in progress"));
        return;
    }
    const Camera::ShotMode mode = modes[size_t(modeIndex)];
    auto pipe = pipeline();
    m_jobs.start([this, cam, mode, modeIndex, pipe] {
        struct BusyGuard {
            std::atomic<bool> &b;
            ~BusyGuard() { b = false; }
        } guard{m_busy};
        { QMutexLocker wait(&m_exposureLock); } // let an auto exposure step in progress finish
        try {
            std::vector<RawFramePtr> shots;
            std::string err;
            const bool ok = cam->captureShots(modeIndex, shots, err, [this, &mode](int done, int total) {
                postProgress(done, total, QString::fromStdString(mode.name));
            });
            if (!ok) {
                postFailure(QString::fromStdString(err));
                return;
            }
            postProgress(int(shots.size()), int(shots.size()), tr("Reconstructing…"));
            auto res = std::make_shared<CaptureResult>();
            PixelShiftOptions opt;
            opt.upscale = mode.upscale;
            opt.signX = -1; // sensor motion moves the image in the opposite direction
            opt.signY = -1;
            res->linear = reconstructPixelShift(shots, mode.offsets, opt);
            res->exposureMs = shots.empty() ? 0 : shots[0]->exposureMs;
            res->gain = shots.empty() ? 1 : shots[0]->gain;
            res->averagedFrames = int(shots.size());
            shots.clear(); // release the raw shots before allocating the outputs
            renderCapture(*res, *pipe, mode.upscale);
            res->upscale = mode.upscale;
            res->kind = "pixelshift-" + std::to_string(mode.shots);
            emit captureFinished(res);
        } catch (const std::bad_alloc &) {
            postFailure(tr("Not enough memory for this capture mode. Close other programs or use a mode with fewer shots."));
        } catch (const std::exception &e) {
            postFailure(QString::fromUtf8(e.what()));
        }
    });
}

void AcquisitionEngine::postProgress(int done, int total, const QString &what)
{
    QMetaObject::invokeMethod(this, [this, done, total, what] { emit captureProgress(done, total, what); },
                              Qt::QueuedConnection);
}

void AcquisitionEngine::postFailure(const QString &message)
{
    QMetaObject::invokeMethod(this, [this, message] { emit captureFailed(message); }, Qt::QueuedConnection);
}

std::deque<RawFramePtr> AcquisitionEngine::grabFrames(const std::shared_ptr<Camera> &cam, int n, double exposureMs,
                                                      int timeoutMs)
{
    QMutexLocker l(&m_mutex);
    m_grabbed.clear();
    m_grabExposureMs = exposureMs;
    m_grabSkip = 1; // the frame in flight when the setting changed
    m_grabWanted = n;
    QDeadlineTimer deadline(timeoutMs);
    // closeCamera() wakes us; a camera that is gone (or replaced) ends the wait
    while (m_grabWanted > 0 && m_camera == cam)
        if (!m_grabCond.wait(&m_mutex, deadline))
            break;
    const bool complete = m_grabWanted == 0;
    m_grabWanted = 0;
    std::deque<RawFramePtr> out;
    out.swap(m_grabbed);
    if (m_camera != cam)
        throw std::runtime_error(tr("The camera was disconnected").toStdString());
    if (!complete)
        throw std::runtime_error(tr("No image from the camera at %1 ms exposure. Check that the live image is running.")
                                     .arg(exposureMs, 0, 'f', 1)
                                     .toStdString());
    return out;
}

void AcquisitionEngine::captureHdr(int exposures, int averageFrames)
{
    std::shared_ptr<Camera> cam = cameraRef();
    if (!cam || !cam->isStreaming()) {
        emit captureFailed(tr("The camera is not streaming. Start the live image first."));
        return;
    }
    if (!cam->supportsHdr()) {
        emit captureFailed(tr("HDR needs raw frames with a known exposure (the Leica DMC6200)."));
        return;
    }
    if (m_busy.exchange(true)) {
        emit captureFailed(tr("Another capture is in progress"));
        return;
    }
    auto pipe = pipeline();
    const int avg = std::clamp(averageFrames, 1, 64);
    m_jobs.start([this, cam, exposures, avg, pipe] {
        // m_busy is set: once any auto exposure step in progress has finished, the
        // exposure is ours until Restore below
        { QMutexLocker wait(&m_exposureLock); }
        const double base = cam->exposure();
        struct Restore { // base exposure back (once) and m_busy cleared, also on errors
            std::atomic<bool> &busy;
            Camera &cam;
            double exposure;
            bool pending = true;
            void now() {
                if (std::exchange(pending, false))
                    cam.setExposure(exposure);
            }
            ~Restore() {
                now();
                busy = false;
            }
        } restore{m_busy, *cam, base};
        try {
            const double maxMs = std::min(cam->exposureRange().max, 4000.0);
            std::vector<RawFramePtr> merged;
            const auto factors = hdrExposureFactors(exposures);
            const int n = int(factors.size());
            for (int i = 0; i < n; ++i) {
                const double ms = std::min(base * factors[size_t(i)], maxMs);
                if (i > 0 && ms <= merged.back()->exposureMs * 1.05)
                    break; // exposure limit reached
                postProgress(i, n, tr("HDR exposure %1 ms").arg(ms, 0, 'f', 1));
                cam->setExposure(ms);
                merged.push_back(averageRawFrames(grabFrames(cam, avg, cam->exposure(), int(avg * (ms + 100) * 3) + 4000)));
            }
            restore.now(); // live image back to normal while merging
            postProgress(n, n, tr("Merging…"));
            auto raw = mergeExposures(merged, cam->blackLevel());
            auto res = std::make_shared<CaptureResult>();
            res->averagedFrames = int(merged.size()) * avg;
            res->exposureMs = raw->exposureMs;
            res->gain = raw->gain;
            res->kind = "hdr-" + std::to_string(merged.size());
            for (const auto &f : merged)
                res->exposureSeriesMs.push_back(f->exposureMs);
            merged.clear();
            res->linear = toLinearRGB(*raw, DemosaicMethod::MalvarHeCutler);
            renderCapture(*res, *pipe);
            emit captureFinished(res);
        } catch (const std::bad_alloc &) {
            postFailure(tr("Not enough memory for the HDR capture."));
        } catch (const std::exception &e) {
            postFailure(QString::fromUtf8(e.what()));
        }
    });
}

void AcquisitionEngine::finishMultifocus()
{
    auto res = std::make_shared<CaptureResult>();
    res->linear = m_stacker.result();
    if (res->linear.empty()) {
        emit captureFailed(tr("Multifocus stack is empty"));
        return;
    }
    std::shared_ptr<const ColorPipeline> pipeline;
    {
        QMutexLocker l(&m_mutex);
        pipeline = m_pipeline;
    }
    res->rendered16 = pipeline->toDisplay16(res->linear);
    res->rendered8 = pipeline->toDisplay8(res->linear);
    res->averagedFrames = m_stacker.frameCount();
    res->kind = "multifocus";
    m_stacker.reset();
    if (m_camera) {
        res->exposureMs = m_camera->exposure();
        res->gain = m_camera->gain();
    }
    m_mode = LiveMode::Normal;
    emit captureFinished(res);
}

void AcquisitionEngine::finishMosaic()
{
    auto res = std::make_shared<CaptureResult>();
    res->linear = m_mosaic.result();
    if (res->linear.empty()) {
        emit captureFailed(tr("Mosaic is empty"));
        return;
    }
    std::shared_ptr<const ColorPipeline> pipeline;
    {
        QMutexLocker l(&m_mutex);
        pipeline = m_pipeline;
    }
    res->rendered16 = pipeline->toDisplay16(res->linear);
    res->rendered8 = pipeline->toDisplay8(res->linear);
    res->averagedFrames = m_mosaic.status().tiles;
    res->kind = "mosaic";
    m_mosaic.reset();
    if (m_camera) {
        res->exposureMs = m_camera->exposure();
        res->gain = m_camera->gain();
    }
    m_mode = LiveMode::Normal;
    emit captureFinished(res);
}

} // namespace lm
