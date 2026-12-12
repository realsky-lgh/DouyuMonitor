#pragma once

#include <QQuickFramebufferObject>
#include <QString>

#include <QSet>
#include <QElapsedTimer>

#include <atomic>
#include <memory>
#include <optional>

#include "media/media_source.h"

struct mpv_event;
struct mpv_handle;
class QTimer;

class MpvQuickItem : public QQuickFramebufferObject {
    Q_OBJECT
    Q_PROPERTY(double sourceFps READ sourceFps NOTIFY streamStatsChanged)
    Q_PROPERTY(double renderedFps READ renderedFps NOTIFY streamStatsChanged)
    Q_PROPERTY(int videoWidth READ videoWidth NOTIFY streamStatsChanged)
    Q_PROPERTY(int videoHeight READ videoHeight NOTIFY streamStatsChanged)
    Q_PROPERTY(QString streamStatsLabel READ streamStatsLabel NOTIFY streamStatsChanged)
    Q_PROPERTY(QString detailedStreamStatsLabel READ detailedStreamStatsLabel NOTIFY streamStatsChanged)

public:
    enum class PlaybackState {
        Idle,
        Loading,
        Playing,
        Paused,
        Ended,
        Error,
    };
    Q_ENUM(PlaybackState)

    explicit MpvQuickItem(QQuickItem *parent = nullptr);
    ~MpvQuickItem() override;

    Renderer *createRenderer() const override;

    bool isMpvInitialized() const noexcept;
    bool isRenderContextReady() const noexcept;
    bool loadLocalMedia(const QString &path);
    bool loadSource(const MediaSource &source);
    bool stop();
    void release();
    bool isMediaLoaded() const noexcept;
    bool isFirstFrameRendered() const noexcept;
    bool setPaused(bool paused);
    bool isPaused() const noexcept;
    bool setMuted(bool muted);
    bool isMuted() const noexcept;
    bool setVolume(int volume);
    int volume() const noexcept;
    bool renderingSuspended() const noexcept;
    void suspendRendering();
    void resumeRendering();
    PlaybackState playbackState() const noexcept;
    QString safeErrorLabel() const;
    double sourceFps() const noexcept;
    double renderedFps() const noexcept;
    int videoWidth() const noexcept;
    int videoHeight() const noexcept;
    QString streamStatsLabel() const;
    QString detailedStreamStatsLabel() const;

#ifdef DOUYU_TESTING
    friend class MpvQuickItemTest;
    static void resetTeardownObservationForTest();
    static bool wasLastCoreTeardownAfterRenderContextReleaseForTest();
    bool usesWakeupCallbackForTest() const noexcept;
    bool usesTimerPollingForTest() const noexcept;
    int pendingEventDrainCountForTest() const noexcept;
    void advanceVideoFramesForTest(quint64 count) noexcept;
#endif

signals:
    void renderContextReady();
    void remoteStreamEnded();
    void playbackFailed();
    void playbackProgress();
    void streamStatsChanged();

protected:
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;

private:
    struct MpvRenderState;
    class MpvRenderer;
    friend class MpvRenderer;

    static void onMpvWakeup(void *ctx);
    static void onMpvUpdate(void *ctx);
    void checkRemoteProgress(qint64 nowMs);
    void resetProgressDeadline(qint64 nowMs);
    void requestFrame();
    void notifyRenderContextReady();
    void pollMpvEvents();
    void handleMpvEvent(const mpv_event *event);
    quint64 beginLoadRequest();
    void setAsyncPlaybackError(QString errorCode);
    void resetMediaState(PlaybackState state);
    void resetStreamStats();
    void updateRenderedFps(qint64 nowMs);
    void scheduleCoreTeardown();

    mpv_handle *mpv_ = nullptr;
    std::shared_ptr<MpvRenderState> renderState_;
    bool mpvInitialized_ = false;
    bool muted_ = true;
    int volume_ = 100;
    QString errorCode_;
    quint64 nextLoadRequestId_ = 3;
    quint64 pendingLoadRequestId_ = 0;
    qint64 activePlaylistEntryId_ = 0;
    QSet<qint64> retiredPlaylistEntryIds_;
    QTimer *playbackProgressTimer_ = nullptr;
    bool remotePlayback_ = false;
    bool userPaused_ = false;
    QElapsedTimer progressClock_;
    qint64 lastProgressAtMs_ = 0;
    qint64 lastVideoFrameAtMs_ = 0;
    quint64 lastVideoFrameSequence_ = 0;
    qint64 lastFpsSampleAtMs_ = 0;
    quint64 lastFpsSampleFrameSequence_ = 0;
    double containerFps_ = 0.0;
    double estimatedFps_ = 0.0;
    double renderedFps_ = 0.0;
    int videoWidth_ = 0;
    int videoHeight_ = 0;
    quint64 pendingProgressRequestId_ = 0;
    std::optional<double> lastObservedTimePos_;
};
