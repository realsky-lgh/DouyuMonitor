#include "ui/mpv_quick_item.h"

#include <QFileInfo>
#include <QCoreApplication>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QQuickOpenGLUtils>
#include <QQuickWindow>
#include <QRunnable>
#include <QTimer>

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <clocale>
#include <cmath>

namespace {

constexpr quint64 kStopMediaRequest = 2;
constexpr quint64 kPauseObservation = 1;
constexpr quint64 kContainerFpsObservation = 101;
constexpr quint64 kEstimatedFpsObservation = 102;
constexpr quint64 kVideoWidthObservation = 103;
constexpr quint64 kVideoHeightObservation = 104;
constexpr int kRemoteProgressCheckIntervalMs = 2'000;
constexpr qint64 kRemoteProgressStallMs = 30'000;

bool isValidObservedFps(double value) noexcept
{
    return std::isfinite(value) && value >= 1.0 && value <= 240.0;
}

#ifdef DOUYU_TESTING
std::atomic_uint64_t g_teardownSequence = 0;
std::atomic_uint64_t g_lastRenderContextReleaseSequence = 0;
std::atomic_uint64_t g_lastCoreTeardownSequence = 0;
#endif

void *getProcAddress(void *, const char *name)
{
    QOpenGLContext *context = QOpenGLContext::currentContext();
    return context != nullptr
        ? reinterpret_cast<void *>(context->getProcAddress(QByteArray(name)))
        : nullptr;
}

QString safeErrorLabelForCode(const QString &errorCode)
{
    if (errorCode == QStringLiteral("LOCAL_MEDIA_UNAVAILABLE")) {
        return QStringLiteral("本地媒体不可用");
    }
    if (errorCode == QStringLiteral("UNSUPPORTED_SOURCE")) {
        return QStringLiteral("不支持的媒体来源");
    }
    if (errorCode == QStringLiteral("PLAYER_UNAVAILABLE")) {
        return QStringLiteral("播放器不可用");
    }
    if (errorCode == QStringLiteral("LOAD_FAILED")) {
        return QStringLiteral("播放地址不可用");
    }
    if (errorCode == QStringLiteral("STOP_FAILED")) {
        return QStringLiteral("停止播放失败");
    }
    if (errorCode == QStringLiteral("PLAYBACK_FAILED")) {
        return QStringLiteral("播放失败");
    }
    if (errorCode == QStringLiteral("PLAYBACK_STALLED")) {
        return QStringLiteral("播放卡顿，正在重连");
    }
    return {};
}

} // namespace

struct MpvQuickItem::MpvRenderState : std::enable_shared_from_this<MpvRenderState> {
    explicit MpvRenderState(MpvQuickItem *item)
        : item_(item)
    {
    }

    void detachItem()
    {
        QMutexLocker locker(&itemMutex_);
        item_ = nullptr;
    }

    void requestFrame()
    {
        if (!acceptUpdates.load() || frameUpdateQueued.exchange(true)) return;

        QMutexLocker locker(&itemMutex_);
        if (!acceptUpdates.load() || item_ == nullptr) {
            frameUpdateQueued.store(false);
            return;
        }
        QMetaObject::invokeMethod(item_, &MpvQuickItem::requestFrame, Qt::QueuedConnection);
    }

    void requestEventDrain()
    {
        if (!acceptUpdates.load() || eventDrainQueued.exchange(true)) return;

        QMutexLocker locker(&itemMutex_);
        if (!acceptUpdates.load() || item_ == nullptr) {
            eventDrainQueued.store(false);
            return;
        }
        QMetaObject::invokeMethod(item_, &MpvQuickItem::pollMpvEvents, Qt::QueuedConnection);
    }

    void notifyRenderContextReady()
    {
        QMutexLocker locker(&itemMutex_);
        if (!acceptUpdates.load() || item_ == nullptr) return;
        QMetaObject::invokeMethod(item_, &MpvQuickItem::notifyRenderContextReady,
                                  Qt::QueuedConnection);
    }

    void releaseRenderContextOnRenderThread()
    {
        mpv_render_context *context = renderContext.exchange(nullptr);
        if (context == nullptr) return;

        mpv_render_context_set_update_callback(context, nullptr, nullptr);
        mpv_render_context_free(context);
        renderContextReady.store(false);
#ifdef DOUYU_TESTING
        g_lastRenderContextReleaseSequence.store(++g_teardownSequence);
#endif
    }

    void destroyCoreOnGuiThread()
    {
        if (renderContext.load() != nullptr) return;
        mpv_handle *mpv = handle.exchange(nullptr);
        if (mpv == nullptr) return;

        mpv_set_wakeup_callback(mpv, nullptr, nullptr);
        wakeupCallbackRegistered.store(false);
#ifdef DOUYU_TESTING
        g_lastCoreTeardownSequence.store(++g_teardownSequence);
#endif
        mpv_terminate_destroy(mpv);
    }

    void queueCoreTeardownOnGuiThread()
    {
        if (coreTeardownQueued.exchange(true)) return;

        QCoreApplication *application = QCoreApplication::instance();
        if (application == nullptr) return;
        const std::shared_ptr<MpvRenderState> state = shared_from_this();
        QMetaObject::invokeMethod(application, [state] { state->destroyCoreOnGuiThread(); },
                                  Qt::QueuedConnection);
    }

    QMutex itemMutex_;
    MpvQuickItem *item_ = nullptr;
    std::atomic<mpv_handle *> handle = nullptr;
    std::atomic<mpv_render_context *> renderContext = nullptr;
    std::atomic_bool rendererAttached = false;
    std::atomic_bool teardownRequested = false;
    std::atomic_bool teardownJobScheduled = false;
    std::atomic_bool coreTeardownQueued = false;
    std::atomic_bool acceptUpdates = true;
    std::atomic_bool frameUpdateQueued = false;
    std::atomic_bool eventDrainQueued = false;
    std::atomic_bool wakeupCallbackRegistered = false;
    std::atomic_bool renderContextReady = false;
    std::atomic_bool renderingSuspended = false;
    std::atomic_bool mediaLoaded = false;
    std::atomic_bool videoConfigured = false;
    std::atomic_bool firstFrameRendered = false;
    std::atomic_uint64_t videoFrameSequence = 0;
    std::atomic<PlaybackState> playbackState = PlaybackState::Idle;
};

class MpvQuickItem::MpvRenderer final : public QQuickFramebufferObject::Renderer {
public:
    explicit MpvRenderer(std::shared_ptr<MpvRenderState> state)
        : state_(std::move(state))
    {
    }

    ~MpvRenderer() override
    {
        if (!state_) return;
        state_->releaseRenderContextOnRenderThread();
        state_->rendererAttached.store(false);
        if (state_->teardownRequested.load()) {
            state_->queueCoreTeardownOnGuiThread();
        }
    }

    QOpenGLFramebufferObject *createFramebufferObject(const QSize &size) override
    {
        // Layout transitions can briefly report a zero-sized tile. Keep the
        // framebuffer valid so the next non-zero geometry can render again.
        hasRenderedFrame_ = false;
        const QSize safeSize(qMax(1, size.width()), qMax(1, size.height()));
        QOpenGLFramebufferObjectFormat format;
        format.setAttachment(QOpenGLFramebufferObject::CombinedDepthStencil);
        return new QOpenGLFramebufferObject(safeSize, format);
    }

    void synchronize(QQuickFramebufferObject *item) override
    {
        Q_UNUSED(item);
        if (state_ != nullptr) state_->rendererAttached.store(true);
    }

    void render() override
    {
        if (state_ == nullptr || state_->teardownRequested.load()) return;
        if (state_->renderingSuspended.load()) {
            hasRenderedFrame_ = false;
            state_->releaseRenderContextOnRenderThread();
            return;
        }
        initializeRenderContext();
        mpv_render_context *context = state_->renderContext.load();
        if (context == nullptr || framebufferObject() == nullptr) return;

        const uint64_t updateFlags = mpv_render_context_update(context);
        if (hasRenderedFrame_ && state_->firstFrameRendered.load()
            && !(updateFlags & MPV_RENDER_UPDATE_FRAME)) {
            return;
        }
        mpv_render_frame_info frameInfo{};
        const mpv_render_param frameInfoParam{MPV_RENDER_PARAM_NEXT_FRAME_INFO, &frameInfo};
        mpv_render_context_get_info(context, frameInfoParam);
        const QSize framebufferSize = framebufferObject()->size();
        mpv_opengl_fbo framebuffer{
            .fbo = static_cast<int>(framebufferObject()->handle()),
            .w = framebufferSize.width(),
            .h = framebufferSize.height(),
            .internal_format = 0,
        };
        int flipY = 1;
        int blockForTargetTime = 0;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &framebuffer},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockForTargetTime},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        const int result = mpv_render_context_render(context, params);
        QQuickOpenGLUtils::resetOpenGLState();
        if (result >= 0) {
            hasRenderedFrame_ = true;
        }
        if (result >= 0 && state_->mediaLoaded.load() && state_->videoConfigured.load()) {
            if ((frameInfo.flags & MPV_RENDER_FRAME_INFO_PRESENT)
                && !(frameInfo.flags & (MPV_RENDER_FRAME_INFO_REDRAW | MPV_RENDER_FRAME_INFO_REPEAT))) {
                ++state_->videoFrameSequence;
            }
            state_->firstFrameRendered.store(true);
            if (state_->playbackState.load() == PlaybackState::Loading) {
                state_->playbackState.store(PlaybackState::Playing);
            }
        }
    }

private:
    void initializeRenderContext()
    {
        if (state_ == nullptr || state_->renderContext.load() != nullptr
            || state_->teardownRequested.load()) {
            return;
        }
        mpv_handle *mpv = state_->handle.load();
        if (mpv == nullptr) return;

        mpv_opengl_init_params glInitParams{
            .get_proc_address = getProcAddress,
            .get_proc_address_ctx = nullptr,
        };
        const char *apiType = MPV_RENDER_API_TYPE_OPENGL;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(apiType)},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInitParams},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        mpv_render_context *context = nullptr;
        if (mpv_render_context_create(&context, mpv, params) < 0) {
            state_->playbackState.store(PlaybackState::Error);
            return;
        }

        state_->renderContext.store(context);
        mpv_render_context_set_update_callback(context, &MpvQuickItem::onMpvUpdate,
                                               state_.get());
        state_->renderContextReady.store(true);
        state_->notifyRenderContextReady();
    }

    std::shared_ptr<MpvRenderState> state_;
    bool hasRenderedFrame_ = false;
};

MpvQuickItem::MpvQuickItem(QQuickItem *parent)
    : QQuickFramebufferObject(parent)
    , renderState_(std::make_shared<MpvRenderState>(this))
{
    setMirrorVertically(true);
    setTextureFollowsItemSize(true);
#ifndef Q_OS_WIN
    // libmpv on POSIX rejects mpv_create() unless LC_NUMERIC is "C", but
    // QGuiApplication applies the user's locale (e.g. zh_CN) during startup.
    std::setlocale(LC_NUMERIC, "C");
#endif
    mpv_ = mpv_create();
    if (mpv_ == nullptr) {
        errorCode_ = QStringLiteral("PLAYER_UNAVAILABLE");
        renderState_->playbackState.store(PlaybackState::Error);
        return;
    }
    renderState_->handle.store(mpv_);

    // Copy-back decoding also works with the shared Qt Quick OpenGL renderer.
    // mpv falls back to software when the codec/device cannot use hardware.
    // Setting video-timing-offset=0 pairs with MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME=0
    // so multiple 60fps players share the Qt Quick render thread without blocking each other.
    mpvInitialized_ = mpv_set_option_string(mpv_, "vo", "libmpv") >= 0
        && mpv_set_option_string(mpv_, "hwdec", "auto-copy") >= 0
        && mpv_set_option_string(mpv_, "video-timing-offset", "0") >= 0
        && mpv_set_option_string(mpv_, "network-timeout", "30") >= 0
        && mpv_initialize(mpv_) >= 0;
    if (!mpvInitialized_) {
        mpv_terminate_destroy(mpv_);
        renderState_->handle.store(nullptr);
        mpv_ = nullptr;
        errorCode_ = QStringLiteral("PLAYER_UNAVAILABLE");
        renderState_->playbackState.store(PlaybackState::Error);
        return;
    }

    mpv_set_property_string(mpv_, "mute", "yes");
    mpv_set_wakeup_callback(mpv_, &MpvQuickItem::onMpvWakeup, renderState_.get());
    renderState_->wakeupCallbackRegistered.store(true);
    mpv_observe_property(mpv_, kPauseObservation, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, kContainerFpsObservation, "container-fps", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, kEstimatedFpsObservation, "estimated-vf-fps", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, kVideoWidthObservation, "video-params/w", MPV_FORMAT_INT64);
    mpv_observe_property(mpv_, kVideoHeightObservation, "video-params/h", MPV_FORMAT_INT64);
    progressClock_.start();
    playbackProgressTimer_ = new QTimer(this);
    playbackProgressTimer_->setObjectName(QStringLiteral("playbackProgressTimer"));
    playbackProgressTimer_->setInterval(kRemoteProgressCheckIntervalMs);
    connect(playbackProgressTimer_, &QTimer::timeout,
            this, [this] { checkRemoteProgress(progressClock_.elapsed()); });
}

MpvQuickItem::~MpvQuickItem()
{
    if (renderState_ != nullptr) {
        renderState_->acceptUpdates.store(false);
        renderState_->detachItem();
    }
    if (mpv_ != nullptr) {
        mpv_set_wakeup_callback(mpv_, nullptr, nullptr);
        renderState_->wakeupCallbackRegistered.store(false);
    }
    release();
    scheduleCoreTeardown();
    mpv_ = nullptr;
}

void MpvQuickItem::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry)
{
    QQuickFramebufferObject::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.width() > 0.0 && newGeometry.height() > 0.0
        && renderState_ != nullptr && renderState_->acceptUpdates.load()) {
        // A transient zero-size FBO may have consumed the last mpv update.
        // Request a fresh scene-graph pass when the tile becomes visible again.
        update();
    }
}

QQuickFramebufferObject::Renderer *MpvQuickItem::createRenderer() const
{
    return new MpvRenderer(renderState_);
}

bool MpvQuickItem::isMpvInitialized() const noexcept
{
    return mpvInitialized_;
}

bool MpvQuickItem::isRenderContextReady() const noexcept
{
    return renderState_ != nullptr && renderState_->renderContextReady.load();
}

bool MpvQuickItem::loadLocalMedia(const QString &path)
{
    const auto source = MediaSource::fromDescriptor(path);
    if (!source.has_value()) {
        renderState_->playbackState.store(PlaybackState::Error);
        errorCode_ = QStringLiteral("LOCAL_MEDIA_UNAVAILABLE");
        return false;
    }
    return loadSource(*source);
}

bool MpvQuickItem::loadSource(const MediaSource &source)
{
    if (!mpvInitialized_ || mpv_ == nullptr) {
        renderState_->playbackState.store(PlaybackState::Error);
        errorCode_ = QStringLiteral("PLAYER_UNAVAILABLE");
        return false;
    }

    QByteArray encodedSource;
    if (source.kind() == MediaSource::Kind::LocalFile) {
        const QFileInfo fileInfo(source.localPath());
        if (!fileInfo.isFile()) {
            renderState_->playbackState.store(PlaybackState::Error);
            errorCode_ = QStringLiteral("LOCAL_MEDIA_UNAVAILABLE");
            return false;
        }
        encodedSource = fileInfo.absoluteFilePath().toUtf8();
    } else if (source.kind() == MediaSource::Kind::RemoteStream) {
        encodedSource = source.remoteUrl().toEncoded();
    } else {
        renderState_->playbackState.store(PlaybackState::Error);
        errorCode_ = QStringLiteral("UNSUPPORTED_SOURCE");
        return false;
    }

    renderState_->mediaLoaded.store(false);
    renderState_->videoConfigured.store(false);
    renderState_->firstFrameRendered.store(false);
    renderState_->playbackState.store(PlaybackState::Loading);
    resetStreamStats();
    remotePlayback_ = source.kind() == MediaSource::Kind::RemoteStream;
    lastObservedTimePos_.reset();
    pendingProgressRequestId_ = 0;
    resetProgressDeadline(progressClock_.elapsed());
    if (playbackProgressTimer_ != nullptr) {
        if (remotePlayback_) playbackProgressTimer_->start();
        else playbackProgressTimer_->stop();
    }
    errorCode_.clear();
    const quint64 loadRequestId = beginLoadRequest();
    const char *args[] = {"loadfile", encodedSource.constData(), "replace", nullptr};
    if (mpv_command_async(mpv_, loadRequestId, args) < 0) {
        pendingLoadRequestId_ = 0;
        renderState_->playbackState.store(PlaybackState::Error);
        errorCode_ = QStringLiteral("LOAD_FAILED");
        return false;
    }
    return true;
}

bool MpvQuickItem::stop()
{
    if (!mpvInitialized_ || mpv_ == nullptr) {
        renderState_->playbackState.store(PlaybackState::Error);
        errorCode_ = QStringLiteral("PLAYER_UNAVAILABLE");
        return false;
    }

    const char *args[] = {"stop", nullptr};
    if (mpv_command_async(mpv_, kStopMediaRequest, args) < 0) {
        renderState_->playbackState.store(PlaybackState::Error);
        errorCode_ = QStringLiteral("STOP_FAILED");
        return false;
    }
    resetMediaState(PlaybackState::Ended);
    remotePlayback_ = false;
    pendingProgressRequestId_ = 0;
    if (playbackProgressTimer_ != nullptr) playbackProgressTimer_->stop();
    return true;
}

void MpvQuickItem::release()
{
    if (mpv_ != nullptr && mpvInitialized_) {
        if (pendingLoadRequestId_ != 0) {
            mpv_abort_async_command(mpv_, pendingLoadRequestId_);
            pendingLoadRequestId_ = 0;
        }
        if (activePlaylistEntryId_ != 0) {
            retiredPlaylistEntryIds_.insert(activePlaylistEntryId_);
            activePlaylistEntryId_ = 0;
        }
        stop();
    }
    resetMediaState(PlaybackState::Idle);
    remotePlayback_ = false;
    lastObservedTimePos_.reset();
    pendingProgressRequestId_ = 0;
    if (playbackProgressTimer_ != nullptr) playbackProgressTimer_->stop();
}

bool MpvQuickItem::isMediaLoaded() const noexcept
{
    return renderState_ != nullptr && renderState_->mediaLoaded.load();
}

bool MpvQuickItem::isFirstFrameRendered() const noexcept
{
    return renderState_ != nullptr && renderState_->firstFrameRendered.load();
}

bool MpvQuickItem::setPaused(bool paused)
{
    if (!mpvInitialized_ || mpv_ == nullptr
        || mpv_set_property_string(mpv_, "pause", paused ? "yes" : "no") < 0) {
        renderState_->playbackState.store(PlaybackState::Error);
        errorCode_ = QStringLiteral("PLAYER_UNAVAILABLE");
        return false;
    }

    userPaused_ = paused;
    resetProgressDeadline(progressClock_.elapsed());
    if (paused) {
        renderState_->playbackState.store(PlaybackState::Paused);
    } else if (renderState_->firstFrameRendered.load()) {
        renderState_->playbackState.store(PlaybackState::Playing);
    } else if (renderState_->mediaLoaded.load()) {
        renderState_->playbackState.store(PlaybackState::Loading);
    }
    return true;
}

bool MpvQuickItem::isPaused() const noexcept
{
    if (!mpvInitialized_ || mpv_ == nullptr) return false;
    int paused = 0;
    return mpv_get_property(mpv_, "pause", MPV_FORMAT_FLAG, &paused) >= 0 && paused != 0;
}

bool MpvQuickItem::setMuted(bool muted)
{
    if (!mpvInitialized_ || mpv_ == nullptr
        || mpv_set_property_string(mpv_, "mute", muted ? "yes" : "no") < 0) {
        renderState_->playbackState.store(PlaybackState::Error);
        errorCode_ = QStringLiteral("PLAYER_UNAVAILABLE");
        return false;
    }
    muted_ = muted;
    return true;
}

bool MpvQuickItem::isMuted() const noexcept
{
    if (!mpvInitialized_ || mpv_ == nullptr) return muted_;
    int muted = 0;
    return mpv_get_property(mpv_, "mute", MPV_FORMAT_FLAG, &muted) >= 0 ? muted != 0 : muted_;
}

bool MpvQuickItem::setVolume(int volume)
{
    if (volume < 0 || volume > 100 || !mpvInitialized_ || mpv_ == nullptr) return false;

    const QByteArray value = QByteArray::number(volume);
    if (mpv_set_property_string(mpv_, "volume", value.constData()) < 0) return false;
    volume_ = volume;
    return true;
}

int MpvQuickItem::volume() const noexcept
{
    return volume_;
}

bool MpvQuickItem::renderingSuspended() const noexcept
{
    return renderState_ != nullptr && renderState_->renderingSuspended.load();
}

void MpvQuickItem::suspendRendering()
{
    if (renderState_ == nullptr || renderState_->renderingSuspended.exchange(true)) return;
    renderState_->frameUpdateQueued.store(false);
    if (progressClock_.isValid()) resetProgressDeadline(progressClock_.elapsed());
    update();
}

void MpvQuickItem::resumeRendering()
{
    if (renderState_ == nullptr || !renderState_->renderingSuspended.exchange(false)) return;
    if (progressClock_.isValid()) resetProgressDeadline(progressClock_.elapsed());
    update();
    if (isRenderContextReady()) emit renderContextReady();
}

MpvQuickItem::PlaybackState MpvQuickItem::playbackState() const noexcept
{
    return renderState_ != nullptr ? renderState_->playbackState.load() : PlaybackState::Error;
}

QString MpvQuickItem::safeErrorLabel() const
{
    return safeErrorLabelForCode(errorCode_);
}

double MpvQuickItem::sourceFps() const noexcept
{
    if (isValidObservedFps(estimatedFps_)) return estimatedFps_;
    if (isValidObservedFps(containerFps_)) return containerFps_;
    return 0.0;
}

double MpvQuickItem::renderedFps() const noexcept
{
    return renderedFps_;
}

int MpvQuickItem::videoWidth() const noexcept
{
    return videoWidth_;
}

int MpvQuickItem::videoHeight() const noexcept
{
    return videoHeight_;
}

QString MpvQuickItem::streamStatsLabel() const
{
    if (renderState_ == nullptr || !renderState_->videoConfigured.load()) return {};
    const double src = sourceFps();
    const double out = renderedFps_;
    const double primaryFps = src >= 1.0 ? src : out;
    QStringList parts;
    if (videoHeight_ > 0) {
        parts.append(QStringLiteral("%1p").arg(videoHeight_));
    }
    if (primaryFps >= 1.0) {
        if (src >= 1.0 && out >= 1.0 && (out + 8.0 < src)) {
            parts.append(QStringLiteral("%1/%2fps").arg(qRound(out)).arg(qRound(src)));
        } else {
            parts.append(QStringLiteral("%1fps").arg(qRound(primaryFps)));
        }
    }
    return parts.join(QLatin1Char(' '));
}

QString MpvQuickItem::detailedStreamStatsLabel() const
{
    if (renderState_ == nullptr || !renderState_->videoConfigured.load()) return {};
    QStringList parts;
    if (videoWidth_ > 0 && videoHeight_ > 0) {
        parts.append(QStringLiteral("%1×%2").arg(videoWidth_).arg(videoHeight_));
    }
    const double src = sourceFps();
    const double out = renderedFps_;
    if (src >= 1.0 && out >= 1.0) {
        parts.append(QStringLiteral("源 %1fps / 渲染 %2fps").arg(qRound(src)).arg(qRound(out)));
    } else if (src >= 1.0) {
        parts.append(QStringLiteral("源 %1fps").arg(qRound(src)));
    } else if (out >= 1.0) {
        parts.append(QStringLiteral("渲染 %1fps").arg(qRound(out)));
    }
    return parts.join(QStringLiteral(" · "));
}

void MpvQuickItem::scheduleCoreTeardown()
{
    const std::shared_ptr<MpvRenderState> state = renderState_;
    if (state == nullptr) return;

    state->teardownRequested.store(true);
    QQuickWindow *quickWindow = window();
    if (quickWindow != nullptr && quickWindow->isVisible()
        && state->rendererAttached.load()
        && quickWindow->isSceneGraphInitialized()) {
        class CoreTeardownJob final : public QRunnable {
        public:
            explicit CoreTeardownJob(std::shared_ptr<MpvRenderState> renderState)
                : renderState_(std::move(renderState))
            {
            }

            void run() override
            {
                renderState_->releaseRenderContextOnRenderThread();
                renderState_->queueCoreTeardownOnGuiThread();
                renderState_->teardownJobScheduled.store(false);
            }

        private:
            std::shared_ptr<MpvRenderState> renderState_;
        };

        if (!state->teardownJobScheduled.exchange(true)) {
            quickWindow->scheduleRenderJob(new CoreTeardownJob(state),
                                           QQuickWindow::AfterSynchronizingStage);
            quickWindow->update();
        }
        return;
    }

    if (!state->rendererAttached.load() && state->renderContext.load() == nullptr) {
        state->destroyCoreOnGuiThread();
    }
}

#ifdef DOUYU_TESTING
void MpvQuickItem::resetTeardownObservationForTest()
{
    g_teardownSequence.store(0);
    g_lastRenderContextReleaseSequence.store(0);
    g_lastCoreTeardownSequence.store(0);
}

bool MpvQuickItem::wasLastCoreTeardownAfterRenderContextReleaseForTest()
{
    return g_lastRenderContextReleaseSequence.load() != 0
        && g_lastCoreTeardownSequence.load() > g_lastRenderContextReleaseSequence.load();
}

bool MpvQuickItem::usesWakeupCallbackForTest() const noexcept
{
    return renderState_ != nullptr && renderState_->wakeupCallbackRegistered.load();
}

bool MpvQuickItem::usesTimerPollingForTest() const noexcept
{
    return false;
}

int MpvQuickItem::pendingEventDrainCountForTest() const noexcept
{
    return renderState_ != nullptr && renderState_->eventDrainQueued.load() ? 1 : 0;
}

void MpvQuickItem::advanceVideoFramesForTest(quint64 count) noexcept
{
    if (renderState_ != nullptr) {
        renderState_->videoFrameSequence.fetch_add(count);
    }
}
#endif

void MpvQuickItem::onMpvWakeup(void *ctx)
{
    auto *state = static_cast<MpvRenderState *>(ctx);
    if (state != nullptr) state->requestEventDrain();
}

void MpvQuickItem::onMpvUpdate(void *ctx)
{
    auto *state = static_cast<MpvRenderState *>(ctx);
    if (state != nullptr) state->requestFrame();
}

void MpvQuickItem::requestFrame()
{
    if (renderState_ == nullptr) return;
    renderState_->frameUpdateQueued.store(false);
    if (renderState_->acceptUpdates.load()) update();
}

void MpvQuickItem::notifyRenderContextReady()
{
    if (isRenderContextReady()) emit renderContextReady();
}

void MpvQuickItem::pollMpvEvents()
{
    const std::shared_ptr<MpvRenderState> state = renderState_;
    if (state == nullptr) return;
    if (mpv_ == nullptr) {
        state->eventDrainQueued.store(false);
        return;
    }
    while (true) {
        mpv_event *event = mpv_wait_event(mpv_, 0);
        if (event == nullptr || event->event_id == MPV_EVENT_NONE) break;
        handleMpvEvent(event);
    }

    state->eventDrainQueued.store(false);

    // Close the race where libmpv queued an event after the drain observed none.
    mpv_event *event = mpv_wait_event(mpv_, 0);
    if (event == nullptr || event->event_id == MPV_EVENT_NONE) return;
    handleMpvEvent(event);
    state->requestEventDrain();
}

void MpvQuickItem::handleMpvEvent(const mpv_event *event)
{
    if (event == nullptr) return;

    switch (event->event_id) {
    case MPV_EVENT_PROPERTY_CHANGE: {
        const auto *property = static_cast<const mpv_event_property *>(event->data);
        if (event->reply_userdata == kPauseObservation && property != nullptr
            && property->format == MPV_FORMAT_FLAG && property->data != nullptr) {
            userPaused_ = *static_cast<const int *>(property->data) != 0;
            resetProgressDeadline(progressClock_.elapsed());
        } else if (event->reply_userdata == kContainerFpsObservation && property != nullptr) {
            const double next = (property->format == MPV_FORMAT_DOUBLE && property->data != nullptr)
                ? *static_cast<const double *>(property->data) : 0.0;
            const double normalized = isValidObservedFps(next) ? next : 0.0;
            if (std::abs(containerFps_ - normalized) >= 0.5) {
                containerFps_ = normalized;
                emit streamStatsChanged();
            }
        } else if (event->reply_userdata == kEstimatedFpsObservation && property != nullptr) {
            const double next = (property->format == MPV_FORMAT_DOUBLE && property->data != nullptr)
                ? *static_cast<const double *>(property->data) : 0.0;
            const double normalized = isValidObservedFps(next) ? next : 0.0;
            if (std::abs(estimatedFps_ - normalized) >= 0.5) {
                estimatedFps_ = normalized;
                emit streamStatsChanged();
            }
        } else if (event->reply_userdata == kVideoWidthObservation && property != nullptr) {
            const int next = (property->format == MPV_FORMAT_INT64 && property->data != nullptr)
                ? static_cast<int>(*static_cast<const qint64 *>(property->data)) : 0;
            const int normalized = next > 0 ? next : 0;
            if (videoWidth_ != normalized) {
                videoWidth_ = normalized;
                emit streamStatsChanged();
            }
        } else if (event->reply_userdata == kVideoHeightObservation && property != nullptr) {
            const int next = (property->format == MPV_FORMAT_INT64 && property->data != nullptr)
                ? static_cast<int>(*static_cast<const qint64 *>(property->data)) : 0;
            const int normalized = next > 0 ? next : 0;
            if (videoHeight_ != normalized) {
                videoHeight_ = normalized;
                emit streamStatsChanged();
            }
        }
        break;
    }
    case MPV_EVENT_GET_PROPERTY_REPLY: {
        if (pendingProgressRequestId_ == 0
            || event->reply_userdata != pendingProgressRequestId_) break;
        pendingProgressRequestId_ = 0;
        if (!remotePlayback_ || userPaused_ || renderingSuspended()
            || !playbackProgressTimer_->isActive()) break;
        const auto *property = static_cast<const mpv_event_property *>(event->data);
        if (event->error < 0 || property == nullptr
            || property->format != MPV_FORMAT_DOUBLE || property->data == nullptr) break;
        const double position = *static_cast<const double *>(property->data);
        if (!std::isfinite(position)) break;
        if (!lastObservedTimePos_ || std::abs(position - *lastObservedTimePos_) > 0.05) {
            const bool advancing = lastObservedTimePos_.has_value();
            lastObservedTimePos_ = position;
            lastProgressAtMs_ = progressClock_.elapsed();
            if (advancing && isFirstFrameRendered()
                && lastProgressAtMs_ - lastVideoFrameAtMs_ < 2 * kRemoteProgressCheckIntervalMs)
                emit playbackProgress();
        }
        break;
    }
    case MPV_EVENT_COMMAND_REPLY:
        if (event->reply_userdata == pendingLoadRequestId_) {
            pendingLoadRequestId_ = 0;
            if (event->error < 0 && renderState_->playbackState.load() != PlaybackState::Ended
                && renderState_->playbackState.load() != PlaybackState::Idle) {
                setAsyncPlaybackError(QStringLiteral("LOAD_FAILED"));
            }
        } else if (event->reply_userdata == kStopMediaRequest && event->error < 0
                   && renderState_->playbackState.load() != PlaybackState::Idle) {
            renderState_->playbackState.store(PlaybackState::Error);
            errorCode_ = QStringLiteral("STOP_FAILED");
        }
        break;
    case MPV_EVENT_START_FILE: {
        const auto *startFile = static_cast<const mpv_event_start_file *>(event->data);
        if (startFile == nullptr || renderState_->playbackState.load() == PlaybackState::Idle
            || retiredPlaylistEntryIds_.contains(startFile->playlist_entry_id)) {
            break;
        }
        activePlaylistEntryId_ = startFile->playlist_entry_id;
        renderState_->playbackState.store(PlaybackState::Loading);
        break;
    }
    case MPV_EVENT_FILE_LOADED:
        if (activePlaylistEntryId_ == 0 || renderState_->playbackState.load() == PlaybackState::Idle
            || renderState_->playbackState.load() == PlaybackState::Ended
            || renderState_->playbackState.load() == PlaybackState::Error) {
            break;
        }
        renderState_->mediaLoaded.store(true);
        update();
        break;
    case MPV_EVENT_VIDEO_RECONFIG:
        if (activePlaylistEntryId_ == 0 || renderState_->playbackState.load() == PlaybackState::Idle
            || renderState_->playbackState.load() == PlaybackState::Ended
            || renderState_->playbackState.load() == PlaybackState::Error) {
            break;
        }
        renderState_->videoConfigured.store(true);
        emit streamStatsChanged();
        update();
        break;
    case MPV_EVENT_END_FILE: {
        if (renderState_->playbackState.load() == PlaybackState::Idle
            && !renderState_->mediaLoaded.load()) {
            break;
        }
        const auto *endFile = static_cast<const mpv_event_end_file *>(event->data);
        if (endFile == nullptr || retiredPlaylistEntryIds_.remove(endFile->playlist_entry_id)
            || endFile->playlist_entry_id != activePlaylistEntryId_) {
            break;
        }
        activePlaylistEntryId_ = 0;
        if (endFile->reason == MPV_END_FILE_REASON_REDIRECT) {
            resetProgressDeadline(progressClock_.elapsed());
            break;
        }
        if ((remotePlayback_ && playbackState() != PlaybackState::Ended
             && (endFile->reason == MPV_END_FILE_REASON_EOF
                 || endFile->reason == MPV_END_FILE_REASON_ERROR))
            || (endFile->error < 0
                && renderState_->playbackState.load() != PlaybackState::Ended)) {
            if (remotePlayback_) {
                const quint64 nextRequestBeforeHandover = nextLoadRequestId_;
                emit remoteStreamEnded();
                if (!remotePlayback_ || playbackState() == PlaybackState::Idle
                    || playbackState() == PlaybackState::Ended) return;
                // RoomSession may synchronously install a prefetched source from
                // the signal. In that case the original end event is retired.
                if (nextLoadRequestId_ != nextRequestBeforeHandover
                    && pendingLoadRequestId_ != 0) return;
            }
            setAsyncPlaybackError(QStringLiteral("PLAYBACK_FAILED"));
        } else {
            renderState_->playbackState.store(PlaybackState::Ended);
            if (playbackProgressTimer_ != nullptr) playbackProgressTimer_->stop();
        }
        break;
    }
    default:
        break;
    }
}

void MpvQuickItem::resetProgressDeadline(qint64 nowMs)
{
    lastProgressAtMs_ = nowMs;
    lastVideoFrameAtMs_ = nowMs;
    lastVideoFrameSequence_ = renderState_->videoFrameSequence.load();
    lastFpsSampleAtMs_ = nowMs;
    lastFpsSampleFrameSequence_ = lastVideoFrameSequence_;
    pendingProgressRequestId_ = 0;
}

void MpvQuickItem::resetStreamStats()
{
    const bool hadStats = containerFps_ > 0.0 || estimatedFps_ > 0.0 || renderedFps_ > 0.0
        || videoWidth_ > 0 || videoHeight_ > 0;
    containerFps_ = 0.0;
    estimatedFps_ = 0.0;
    renderedFps_ = 0.0;
    videoWidth_ = 0;
    videoHeight_ = 0;
    if (progressClock_.isValid()) {
        lastFpsSampleAtMs_ = progressClock_.elapsed();
    }
    if (renderState_ != nullptr) {
        lastFpsSampleFrameSequence_ = renderState_->videoFrameSequence.load();
    }
    if (hadStats) emit streamStatsChanged();
}

void MpvQuickItem::updateRenderedFps(qint64 nowMs)
{
    if (renderState_ == nullptr) return;
    const quint64 sequence = renderState_->videoFrameSequence.load();
    const qint64 elapsedMs = nowMs - lastFpsSampleAtMs_;
    if (elapsedMs < 1000) return;

    const quint64 deltaFrames = sequence >= lastFpsSampleFrameSequence_
        ? (sequence - lastFpsSampleFrameSequence_) : 0;
    lastFpsSampleAtMs_ = nowMs;
    lastFpsSampleFrameSequence_ = sequence;

    const double nextFps = deltaFrames > 0
        ? (static_cast<double>(deltaFrames) * 1000.0 / static_cast<double>(elapsedMs))
        : 0.0;
    const double clamped = isValidObservedFps(nextFps) ? nextFps : 0.0;
    if (std::abs(renderedFps_ - clamped) >= 0.5) {
        renderedFps_ = clamped;
        emit streamStatsChanged();
    }
}

void MpvQuickItem::checkRemoteProgress(qint64 nowMs)
{
    if (!remotePlayback_ || mpv_ == nullptr || playbackProgressTimer_ == nullptr
        || !playbackProgressTimer_->isActive()) return;
    if (renderingSuspended() || userPaused_) {
        resetProgressDeadline(nowMs);
        return;
    }
    updateRenderedFps(nowMs);
    const auto sequence = renderState_->videoFrameSequence.load();
    if (sequence != lastVideoFrameSequence_) {
        lastVideoFrameSequence_ = sequence;
        lastVideoFrameAtMs_ = nowMs;
    }
    if (nowMs - lastProgressAtMs_ >= kRemoteProgressStallMs
        || (isFirstFrameRendered() && renderState_->videoConfigured.load()
            && nowMs - lastVideoFrameAtMs_ >= kRemoteProgressStallMs)) {
        qWarning() << "remote playback stalled; requesting source recovery";
        setAsyncPlaybackError(QStringLiteral("PLAYBACK_STALLED"));
        return;
    }
    if (pendingProgressRequestId_ != 0) return;
    const quint64 requestId = nextLoadRequestId_++;
    if (mpv_get_property_async(mpv_, requestId, "time-pos", MPV_FORMAT_DOUBLE) >= 0)
        pendingProgressRequestId_ = requestId;
}

quint64 MpvQuickItem::beginLoadRequest()
{
    if (pendingLoadRequestId_ != 0 && mpv_ != nullptr) {
        mpv_abort_async_command(mpv_, pendingLoadRequestId_);
    }
    if (activePlaylistEntryId_ != 0) {
        retiredPlaylistEntryIds_.insert(activePlaylistEntryId_);
        activePlaylistEntryId_ = 0;
    }
    pendingLoadRequestId_ = nextLoadRequestId_++;
    return pendingLoadRequestId_;
}

void MpvQuickItem::setAsyncPlaybackError(QString errorCode)
{
    if (playbackProgressTimer_ != nullptr) playbackProgressTimer_->stop();
    pendingProgressRequestId_ = 0;
    const bool wasError = renderState_->playbackState.load() == PlaybackState::Error;
    renderState_->playbackState.store(PlaybackState::Error);
    errorCode_ = std::move(errorCode);
    if (!wasError) emit playbackFailed();
}

void MpvQuickItem::resetMediaState(PlaybackState state)
{
    renderState_->mediaLoaded.store(false);
    renderState_->videoConfigured.store(false);
    renderState_->firstFrameRendered.store(false);
    renderState_->playbackState.store(state);
    errorCode_.clear();
    resetStreamStats();
    update();
}
