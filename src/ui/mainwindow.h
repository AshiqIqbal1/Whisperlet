#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include "audiorecorder.h"
#include "jobgate.h"
#include "transcriptcard.h"

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QList>
#include <QMainWindow>
#include <QSet>

#include <memory>
#include <vector>

class AudioRecorder;
class GlobalHotkey;
class ModelManager;
class QLabel;
class QLineEdit;
class QScrollArea;
class QMediaPlayer;
class QAudioOutput;
class QTimer;
class QVBoxLayout;
class QWidget;
class RecordButton;
class RecordingPill;
class WhisperEngine;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private slots:
    void toggleRecording();
    void onRecordingProcessed(); // denoise/condition/resample finished off the UI thread
    void applyFilter(const QString &needle);
    void openSettings();

private:
    QWidget *buildHeader();
    QWidget *buildList();
    QWidget *buildFooter();

    // Runs whisper on a worker thread; samples must be 16kHz mono float32.
    // clipId is empty for fresh recordings (a new id is minted and the clip
    // saved), non-empty when re-transcribing an existing card's audio.
    // dictated = hotkey recording made while another app had focus; the
    // result is pasted into that app instead of only landing in the list.
    void runTranscription(std::vector<float> samples, int durationSec,
                          const QString &clipId, bool dictated);

    bool ensureModelReady(); // downloaded? if not, nudges user to Settings
    void promptForAccessibility(); // one-shot dialog with a deep link to the pane
    void watchForAccessibility();  // retry tap registration until granted
    void requestMicrophoneAccess(); // prompt once at startup, never mid-dictation
    bool keepAudio() const;  // user opted to retain clips after transcription
    void purgeStoredAudio();
    // Clip ids still in use: every card, plus a take being transcribed.
    QSet<QString> referencedClipIds() const;
    void refreshHint();
    void addCard(const Transcript &t, bool atTop);
    void removeTranscript(const QString &id);
    void playClip(const QString &id);
    void retranscribe(const QString &id);
    void persist();
    void refreshEmptyState();
    void flashStatus(const QString &message);
    void refuseJob(JobGate::Refusal why);
    void endJob();

    // --- ui ---
    QLineEdit    *m_search = nullptr;
    QVBoxLayout  *m_listLayout = nullptr;
    QScrollArea  *m_scroll = nullptr;
    QWidget      *m_emptyState = nullptr;
    QLabel       *m_emptyLabel = nullptr;
    RecordButton *m_record = nullptr;
    QLabel       *m_status = nullptr;
    QLabel       *m_hint = nullptr;
    QTimer       *m_statusTimer = nullptr;
    QTimer       *m_accessibilityWatch = nullptr;

    // --- engine & io ---
    ModelManager  *m_models = nullptr;
    AudioRecorder *m_recorder = nullptr;
    GlobalHotkey  *m_hotkey = nullptr;
    QMediaPlayer  *m_player = nullptr;
    QAudioOutput  *m_audioOut = nullptr;

    std::unique_ptr<WhisperEngine> m_engine;
    QFutureWatcher<QString> m_transcribeWatcher;
    QFutureWatcher<bool> m_preloadWatcher;
    QFutureWatcher<AudioRecorder::ProcessedRecording> m_processWatcher;
    RecordingPill *m_pill = nullptr;
    JobGate m_jobs; // preload, or a recording/drop/Retry from start to transcript
    bool m_dictating = false; // current recording started via the global hotkey
    bool m_askedForAccessibility = false; // prompt at most once per run

    // Full-quality copy of the just-finished recording, held until the
    // transcription job mints an id to save it under.
    std::vector<float> m_pendingClipAudio;
    int m_pendingClipRate = 16000;

    QElapsedTimer m_recordClock;
    QList<TranscriptCard *> m_cards;

    // tests/clearall_confirm_test.cpp adds a card and persists while the
    // Clear all box is open, the way a finishing transcription does.
    friend struct MainWindowTestAccess;
};

#endif // MAINWINDOW_H
