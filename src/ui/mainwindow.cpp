#include "mainwindow.h"

#include "audioclipstore.h"
#include "audioutil.h"
#include "audiofiledecoder.h"
#include "audiorecorder.h"
#include "globalhotkey.h"
#include "icons.h"
#include "modelcatalog.h"
#include "modelmanager.h"
#include "recordbutton.h"
#include "recordingpill.h"
#include "settingsdialog.h"
#include "textinjector.h"
#include "theme.h"
#include "titlebar.h"
#include "transcriptstore.h"
#include "whisperengine.h"

#include <QApplication>
#include <QAudioDevice>
#include <QAudioOutput>
#include <QClipboard>
#include <QCloseEvent>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMediaDevices>
#include <QMediaPlayer>
#include <QDebug>
#include <QMenu>
#include <QMessageBox>
#include <QPermissions>
#include <QMimeData>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSettings>
#include <QStatusBar>
#include <QTimer>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>
#include <QtConcurrent>

#include <algorithm>

namespace {
constexpr int kWindowW = 560;
constexpr int kWindowH = 760;
}

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , m_engine(std::make_unique<WhisperEngine>())
{
    setWindowTitle(tr("Whisperlet"));
    resize(kWindowW, kWindowH);
    setAcceptDrops(true);
    setStyleSheet(Theme::styleSheet());

    // Custom chrome: hide the OS title bar, TitleBar below provides logo,
    // drag area and window buttons. The status bar's size grip keeps the
    // window resizable. Translucency lets #root paint rounded corners.
    setWindowFlag(Qt::FramelessWindowHint, true);
    setAttribute(Qt::WA_TranslucentBackground, true);

    m_models = new ModelManager(this);
    m_recorder = new AudioRecorder(this);
    connect(m_recorder, &AudioRecorder::levelChanged, this, [this](qreal level) {
        m_record->setLevel(level);
        m_pill->setLevel(level); // drives the meter on the floating pill
    });

    m_player = new QMediaPlayer(this);
    m_audioOut = new QAudioOutput(this);
    m_player->setAudioOutput(m_audioOut);
    // Without this, a clip that fails to decode (unsupported codec, missing
    // multimedia backend plugin, bad output device) fails completely
    // silently — pressing play just does nothing, with no way to tell why.
    connect(m_player, &QMediaPlayer::errorOccurred, this,
            [this](QMediaPlayer::Error, const QString &errorString) {
                flashStatus(tr("Couldn't play that recording: %1").arg(errorString));
            });

    auto *root = new QWidget(this);
    root->setObjectName(QStringLiteral("root"));
    auto *outer = new QVBoxLayout(root);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    outer->addWidget(new TitleBar(root));

    auto *content = new QWidget(root);
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(20, 6, 20, 16);
    layout->setSpacing(14);

    layout->addWidget(buildHeader());
    layout->addWidget(buildList(), /*stretch=*/1);
    layout->addWidget(buildFooter());

    outer->addWidget(content, /*stretch=*/1);
    setCentralWidget(root);

    // Start with focus on the record button, not the search box (the first
    // widget in the tab chain), so Space records right after launch instead
    // of typing into the search field.
    m_record->setFocus();

    m_pill = new RecordingPill; // top-level tool window, parentless on purpose

    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("statusLabel"));
    m_status->setAlignment(Qt::AlignCenter);
    statusBar()->addWidget(m_status, /*stretch=*/1); // centered, full width
    // The status bar sits BELOW the central widget, so it owns the window's
    // bottom corners — round them here, #root rounds only the top pair.
    statusBar()->setStyleSheet(QStringLiteral(
        "QStatusBar{background:#141416;border-top:1px solid #26262A;"
        "border-bottom-left-radius:12px;border-bottom-right-radius:12px;}"));

    m_statusTimer = new QTimer(this);
    m_statusTimer->setSingleShot(true);
    connect(m_statusTimer, &QTimer::timeout, this, [this] { m_status->clear(); });

    connect(&m_processWatcher, &QFutureWatcher<AudioRecorder::ProcessedRecording>::finished,
            this, &MainWindow::onRecordingProcessed);

    connect(&m_transcribeWatcher, &QFutureWatcher<QString>::finished, this, [this] {
        m_pill->hide();
        const QString text = m_transcribeWatcher.result();
        if (text.isEmpty()) {
            flashStatus(tr("Transcription failed: %1").arg(m_engine->lastError()));
            endJob();
            return;
        }

        const auto props = m_transcribeWatcher.property("job").toMap();
        const QString clipId = props.value(QStringLiteral("clipId")).toString();
        const int durationSec = props.value(QStringLiteral("durationSec")).toInt();
        const bool isRetry = props.value(QStringLiteral("isRetry")).toBool();
        const bool dictated = props.value(QStringLiteral("dictated")).toBool();

        // Dictation: drop the text into whatever app the user is in.
        if (dictated && QSettings().value(QStringLiteral("pasteAfterDictation"), true).toBool()) {
            if (TextInjector::canInject()) {
                TextInjector::pasteIntoActiveApp(text);
            } else {
                // The text is never lost: clipboard first, then explain once.
                QGuiApplication::clipboard()->setText(text);
                flashStatus(tr("Copied to clipboard. Accessibility permission needed to type."));

                // Not while closing: the modal box would hold the close up.
                if (!m_jobs.closing())
                    promptForAccessibility(true);
            }
        }

        if (isRetry) {
            // Update the existing card in place. Re-adding it would move an
            // old transcript to the top, out of date order, and that order
            // is what persist() saves.
            for (auto *card : std::as_const(m_cards)) {
                if (card->data().id == clipId) {
                    card->setText(text);
                    break;
                }
            }
        } else {
            addCard({clipId, text, QDateTime::currentDateTime(), durationSec}, true);
        }
        persist();
        // Show the real timing so slowness is diagnosable, not mysterious.
        flashStatus(tr("Done in %1s")
                        .arg(m_engine->lastTranscribeMs() / 1000.0, 0, 'f', 1));
        endJob();
    });

    // Global hotkey — works even when another app has focus. Combo is
    // user-configurable in Settings; saved as a portable key string.
    //
    // Pressed while another app is focused = dictation: record WITHOUT
    // raising our window (the target text field must keep focus), show the
    // floating pill, and paste the result into that app when done.
    m_hotkey = new GlobalHotkey(this);
    connect(m_hotkey, &GlobalHotkey::activated, this, [this] {
        // The hotkey is always dictation: press it, carry on working (click
        // into whatever field you want), press again and the text lands
        // there. We never raise or focus our own window doing this.
        if (!m_recorder->isRecording())
            m_dictating = true;
        toggleRecording();
    });
    QSettings settings;
    if (settings.value(QStringLiteral("hotkeyMode")).toString() == QStringLiteral("tap")) {
        // Default differs by platform: tapping the Windows key on its own
        // opens the Start menu, so Right Alt is the sane default there.
#ifdef Q_OS_WIN
        constexpr auto kDefaultTapKey = GlobalHotkey::ModKey::RightAlt;
#else
        constexpr auto kDefaultTapKey = GlobalHotkey::ModKey::RightCmd;
#endif
        const auto key = GlobalHotkey::ModKey(
            settings.value(QStringLiteral("modTapKey"), int(kDefaultTapKey)).toInt());
        // Keep the user's choice even if it can't register yet: silently
        // falling back to a different shortcut is why tapping the key
        // appeared to do nothing at all.
        if (!m_hotkey->setModifierTap(key)) {
            if (m_hotkey->needsAccessibility())
                watchForAccessibility();
            else
                flashStatus(tr("Shortcut %1 could not be registered")
                                .arg(GlobalHotkey::modKeyLabel(key)));
        }
    } else {
        const QString savedCombo = settings.value(QStringLiteral("globalHotkey")).toString();
        QKeySequence combo = savedCombo.isEmpty()
            ? GlobalHotkey::defaultSequence()
            : QKeySequence(savedCombo, QKeySequence::PortableText);

        // Repair shortcuts saved before we validated them. Shift plus a
        // letter is just a capital letter, so it fires while typing.
        const Qt::KeyboardModifiers mods =
            combo.isEmpty() ? Qt::NoModifier : combo[0].keyboardModifiers();
        if (!(mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
            combo = GlobalHotkey::defaultSequence();
            settings.setValue(QStringLiteral("globalHotkey"),
                              combo.toString(QKeySequence::PortableText));
        }
        if (!m_hotkey->setSequence(combo) && !m_hotkey->setSequence(GlobalHotkey::defaultSequence()))
            flashStatus(tr("Global hotkey unavailable (in use by another app)"));
    }
    refreshHint();

    // Restore previous sessions' transcripts.
    const QList<Transcript> saved = TranscriptStore::load();
    for (const Transcript &t : saved)
        addCard(t, false);

    refreshEmptyState();

    qInfo() << "[perm] accessibility(canInject)=" << TextInjector::canInject();

    // Ask for microphone access up front. Left to the first recording, the
    // system prompt appears mid-dictation and pulls the whole desktop into
    // this app, which is exactly what we're trying not to do.
    requestMicrophoneAccess();

    // Preload the active model in the background. Without this the first
    // transcription silently pays the full model load (large-v3-turbo is a
    // 1.6GB read — many seconds on a laptop) and looks like the app hung.
    // m_jobs gates transcription until the engine is ready.
    // A model file with no verification sidecar (carried over from an older
    // version) is hashed once here first, and only loaded if it matches.
    connect(&m_preloadWatcher, &QFutureWatcher<bool>::finished, this, [this] {
        const QString id = m_models->activeModelId();
        if (m_preloadWatcher.result())
            flashStatus(tr("Model ready (loaded in %1s)")
                            .arg(m_engine->lastLoadMs() / 1000.0, 0, 'f', 1));
        else if (!m_models->isDownloaded(id))
            flashStatus(tr("Model \"%1\" failed its integrity check. Download it again in Settings.")
                            .arg(id));
        endJob();
    });
    const QString activeId = m_models->activeModelId();
    if (m_models->isDownloaded(activeId) || m_models->needsVerification(activeId)) {
        const QString path = m_models->localPath(activeId);
        m_jobs.begin();
        flashStatus(tr("Loading model…"));
        const ModelManager *models = m_models;
        WhisperEngine *engine = m_engine.get();
        m_preloadWatcher.setFuture(QtConcurrent::run([models, engine, activeId, path] {
            return models->verifyLocalFile(activeId) && engine->loadModel(path);
        }));
    }
}

MainWindow::~MainWindow()
{
    // closeEvent() normally holds the window open until the job is done.
    // This covers the event loop ending without a close getting through:
    // never free m_engine under a running worker. Queued finished signals
    // die with us, so nothing new starts after these waits.
    if (m_preloadWatcher.isRunning())
        m_preloadWatcher.waitForFinished();
    if (m_processWatcher.isRunning())
        m_processWatcher.waitForFinished();
    if (m_transcribeWatcher.isRunning())
        m_transcribeWatcher.waitForFinished();
    delete m_pill; // parentless top-level window, not in our child tree
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    // Mid-job, waiting on the current worker is not enough: its finished
    // signal is queued and would start the next step (decode -> whisper,
    // process -> whisper) after the window and its engine are gone. Stay
    // open instead, let the job run to the end so a just-stopped recording
    // is still saved, and endJob() closes for real. The window stays
    // visible on purpose: closing a hidden window never counts as the last
    // one closing, so the app would not quit.
    if (!m_jobs.requestClose()) {
        refuseJob(JobGate::Refusal::Closing);
        event->ignore();
        return;
    }
    persist();
    QMainWindow::closeEvent(event);
}

QWidget *MainWindow::buildHeader()
{
    auto *wrap = new QWidget(this);
    auto *row = new QHBoxLayout(wrap);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(10);

    auto *searchIcon = new QLabel(wrap);
    searchIcon->setPixmap(Icons::icon(Icons::Search, Theme::TextFaint, 15).pixmap(15, 15));

    m_search = new QLineEdit(wrap);
    m_search->setObjectName(QStringLiteral("searchBar"));
    m_search->setPlaceholderText(tr("Search in transcriptions"));
    m_search->setAccessibleName(tr("Search transcriptions"));
    m_search->setClearButtonEnabled(true);
    connect(m_search, &QLineEdit::textChanged, this, &MainWindow::applyFilter);

    // Icon lives visually inside the field via a leading-margin trick.
    m_search->setTextMargins(24, 0, 0, 0);
    searchIcon->setParent(m_search);
    searchIcon->move(12, 11);

    row->addWidget(m_search, 1);
    return wrap;
}

QWidget *MainWindow::buildList()
{
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // No visible scrollbar: the list still scrolls by wheel/trackpad, it
    // just doesn't put a rail down the side of a narrow window.
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    m_scroll = scroll;

    auto *body = new QWidget(scroll);
    body->setObjectName(QStringLiteral("scrollBody"));
    m_listLayout = new QVBoxLayout(body);
    m_listLayout->setContentsMargins(2, 2, 2, 2);
    m_listLayout->setSpacing(12);
    m_listLayout->addStretch(1); // keeps cards top-aligned as list grows/shrinks

    m_emptyState = new QWidget(body);
    auto *emptyLay = new QVBoxLayout(m_emptyState);
    emptyLay->setContentsMargins(0, 72, 0, 0);
    m_emptyLabel = new QLabel(m_emptyState); // text set by refreshEmptyState()
    m_emptyLabel->setObjectName(QStringLiteral("emptyTitle"));
    m_emptyLabel->setAlignment(Qt::AlignCenter);
    m_emptyLabel->setWordWrap(true);
    m_emptyLabel->setTextFormat(Qt::PlainText);
    emptyLay->addWidget(m_emptyLabel);
    m_listLayout->insertWidget(0, m_emptyState);

    scroll->setWidget(body);
    return scroll;
}

QWidget *MainWindow::buildFooter()
{
    auto *wrap = new QWidget(this);
    auto *outer = new QVBoxLayout(wrap);
    outer->setContentsMargins(0, 4, 0, 0);
    outer->setSpacing(10);

    m_record = new RecordButton(wrap);
    connect(m_record, &QAbstractButton::clicked, this, &MainWindow::toggleRecording);

    auto *centerRow = new QHBoxLayout;
    centerRow->addStretch(1);
    centerRow->addWidget(m_record);
    centerRow->addStretch(1);
    outer->addLayout(centerRow);

    auto *bottomRow = new QHBoxLayout;
    bottomRow->setSpacing(8);

    m_hint = new QLabel(wrap);
    m_hint->setObjectName(QStringLiteral("hint"));
    bottomRow->addWidget(m_hint);
    bottomRow->addStretch(1);

    auto *mic = new QToolButton(wrap);
    mic->setObjectName(QStringLiteral("footerBtn"));
    mic->setIcon(Icons::icon(Icons::Mic, Theme::TextMuted, 16));
    mic->setToolTip(tr("Input device"));
    mic->setAccessibleName(mic->toolTip());
    connect(mic, &QToolButton::clicked, this, [this, mic] {
        // Fresh menu on every click — device list changes as mics (un)plug.
        QMenu menu(this);
        // The sheet rounds the popup's corners; translucency is what lets the
        // area outside that radius stay clear, same as #root and the pill.
        menu.setAttribute(Qt::WA_TranslucentBackground, true);
        const QByteArray currentId = QSettings().value(QStringLiteral("inputDeviceId")).toByteArray();

        auto *systemDefault = menu.addAction(tr("System default"));
        systemDefault->setCheckable(true);
        systemDefault->setChecked(currentId.isEmpty());
        connect(systemDefault, &QAction::triggered, this, [this] {
            QSettings().remove(QStringLiteral("inputDeviceId"));
            flashStatus(tr("Microphone: system default"));
        });

        const auto devices = QMediaDevices::audioInputs();
        for (const QAudioDevice &d : devices) {
            auto *act = menu.addAction(d.description());
            act->setCheckable(true);
            act->setChecked(d.id() == currentId);
            connect(act, &QAction::triggered, this, [this, d] {
                QSettings().setValue(QStringLiteral("inputDeviceId"), d.id());
                flashStatus(tr("Microphone: %1").arg(d.description()));
            });
        }
        menu.exec(mic->mapToGlobal(QPoint(0, -menu.sizeHint().height() - 4)));
    });
    bottomRow->addWidget(mic);

    auto *trash = new QToolButton(wrap);
    trash->setObjectName(QStringLiteral("footerBtn"));
    trash->setIcon(Icons::icon(Icons::Trash, Theme::TextMuted, 16));
    trash->setToolTip(tr("Clear all"));
    trash->setAccessibleName(trash->toolTip());
    connect(trash, &QToolButton::clicked, this, [this] {
        if (m_cards.isEmpty())
            return;

        // Clear all has no undo and takes every transcript, not only the
        // ones a search is showing, so say exactly that before deleting.
        const int total = int(m_cards.size());
        const QString needle = m_search->text();
        QSet<QString> counted;
        int shown = 0;
        for (const auto *card : std::as_const(m_cards)) {
            counted.insert(card->data().id);
            if (card->matches(needle))
                ++shown;
        }
        QMessageBox box(this);
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(tr("Clear all"));
        box.setText(total == 1 ? tr("Delete your only transcript?")
                               : tr("Delete all %1 transcripts?").arg(total));
        QString detail = tr("Kept recordings are deleted too. This can't be undone.");
        const int hidden = total - shown;
        if (hidden == 1)
            detail.prepend(tr("This includes 1 transcript hidden by the current search. "));
        else if (hidden > 1)
            detail.prepend(tr("This includes %1 transcripts hidden by the current search. ").arg(hidden));
        box.setInformativeText(detail);
        const QAbstractButton *deleteBtn = box.addButton(tr("Delete All"), QMessageBox::DestructiveRole);
        box.setDefaultButton(box.addButton(QMessageBox::Cancel));
        box.exec();
        if (box.clickedButton() != deleteBtn)
            return;

        m_cards.removeIf([&](TranscriptCard *card) {
            if (!counted.contains(card->data().id))
                return false;
            AudioClipStore::remove(card->data().id);
            card->deleteLater();
            return true;
        });
        persist();
        refreshEmptyState();
        flashStatus(tr("Cleared"));
    });
    bottomRow->addWidget(trash);

    auto *settings = new QToolButton(wrap);
    settings->setObjectName(QStringLiteral("footerBtn"));
    settings->setIcon(Icons::icon(Icons::Settings, Theme::TextMuted, 16));
    settings->setToolTip(tr("Settings"));
    settings->setAccessibleName(settings->toolTip());
    connect(settings, &QToolButton::clicked, this, &MainWindow::openSettings);
    bottomRow->addWidget(settings);

    outer->addLayout(bottomRow);
    return wrap;
}

void MainWindow::requestMicrophoneAccess()
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    QMicrophonePermission mic;
    switch (qApp->checkPermission(mic)) {
    case Qt::PermissionStatus::Undetermined:
        qApp->requestPermission(mic, this, [this](const QPermission &granted) {
            if (granted.status() != Qt::PermissionStatus::Granted)
                flashStatus(tr("Microphone access denied. Enable Whisperlet under "
                               "Privacy & Security, Microphone."));
        });
        break;
    case Qt::PermissionStatus::Denied:
        flashStatus(tr("Microphone access is off. Enable Whisperlet under "
                       "Privacy & Security, Microphone."));
        break;
    case Qt::PermissionStatus::Granted:
        break;
    }
#endif
}

void MainWindow::watchForAccessibility(bool prompt)
{
    if (m_accessibilityWatch)
        return; // already waiting

    flashStatus(tr("Shortcut needs Accessibility permission"));
    if (prompt)
        promptForAccessibility();

    // The permission is granted outside our process, and macOS gives no
    // notification for it, so poll until the tap registers. Cheap, and it
    // stops the moment the shortcut is live or the user picks a combo.
    // Retrying whenever the tap isn't live (rather than only while
    // needsAccessibility() says so) is what lets a grant made mid-session
    // take effect: once access is on, needsAccessibility() is false but the
    // tap still has to be registered.
    m_accessibilityWatch = new QTimer(this);
    m_accessibilityWatch->setInterval(2000);
    connect(m_accessibilityWatch, &QTimer::timeout, this, [this] {
        const auto stopWatching = [this] {
            m_accessibilityWatch->stop();
            m_accessibilityWatch->deleteLater();
            m_accessibilityWatch = nullptr;
        };
        if (!m_hotkey->isModifierTapMode() || m_hotkey->isActive()) {
            stopWatching();
            return;
        }
        if (m_hotkey->isSuspended())
            return; // Settings is open; resume() registers when it closes
        if (m_hotkey->retryRegistration()) {
            flashStatus(tr("Shortcut active: tap %1").arg(m_hotkey->comboLabel()));
            refreshHint();
        } else if (!m_hotkey->needsAccessibility()) {
            // Access is on but the tap still won't register, so retrying
            // won't help. Say so once instead of failing silently forever.
            flashStatus(tr("Shortcut %1 could not be registered")
                            .arg(m_hotkey->comboLabel()));
            stopWatching();
        }
    });
    m_accessibilityWatch->start();
}

void MainWindow::promptForAccessibility(bool transcriptCopied)
{
    // Ask at most once per run; re-prompting on every dictation is what made
    // this feel like it asks "every single time". The grant happens in
    // System Settings while we run, so check it again right now rather than
    // trusting whatever a caller saw earlier.
    if (m_askedForAccessibility || TextInjector::canInject())
        return;
    m_askedForAccessibility = true;

    QMessageBox box(this);
    box.setIcon(QMessageBox::Information);
    box.setWindowTitle(tr("Permission needed"));
    box.setText(tr("Whisperlet needs Accessibility access to type into other apps."));
    // The second sentence is for a switch that already shows on: macOS ties
    // the grant to the app's signature, so after an update the old entry can
    // stay on while this build is still untrusted. The clipboard sentence is
    // only for the dictation fallback, since the shortcut path asks before any
    // dictation has happened.
    QString info = tr("Open Privacy & Security → Accessibility, then switch "
                      "Whisperlet on. If it is already on, remove it with "
                      "the − button, then add Whisperlet back and switch "
                      "it on.");
    if (transcriptCopied)
        info += QLatin1Char(' ') + tr("Your transcript was copied to the clipboard in the meantime.");
    box.setInformativeText(info);
    const QAbstractButton *openBtn = box.addButton(tr("Open Settings"), QMessageBox::AcceptRole);
    box.addButton(tr("Later"), QMessageBox::RejectRole);
    box.exec();

    if (box.clickedButton() == openBtn) {
        // requestPermission() is what registers us in the Accessibility
        // list; openPermissionSettings() then takes the user straight there.
        TextInjector::requestPermission();
        TextInjector::openPermissionSettings();
    }
}

bool MainWindow::keepAudio() const
{
    return QSettings().value(QStringLiteral("keepAudio"), false).toBool();
}

void MainWindow::purgeStoredAudio()
{
    for (auto *card : std::as_const(m_cards)) {
        AudioClipStore::remove(card->data().id);
        card->setAudioAvailable(false);
    }
}

void MainWindow::openSettings()
{
    // Release the OS hotkey registration while the dialog is open. A
    // registered combo is consumed by the OS before the shortcut editor
    // field ever sees it (worst on Windows, where WM_HOTKEY eats the
    // keystroke entirely) — which made the editor look like it kept
    // resetting to the old combo. setSequence() during suspension just
    // stores the combo; resume() re-registers whatever is current.
    m_hotkey->suspend();
    SettingsDialog dialog(m_models, m_hotkey, this);
    dialog.exec();
    if (!keepAudio())
        purgeStoredAudio(); // user turned keeping off — clear what's stored

    if (!m_hotkey->resume()) {
        // A tap key waiting on Accessibility is not a clash with another app:
        // say so, and keep retrying so it goes live once access is granted.
        // Settings already sent the user to System Settings for it, so
        // don't stack the modal prompt on top.
        if (m_hotkey->needsAccessibility())
            watchForAccessibility(false);
        else
            flashStatus(tr("Shortcut %1 is in use by another app. Pick a different one.")
                            .arg(m_hotkey->comboLabel()));
    }
    refreshHint(); // combo may have changed
}

void MainWindow::refreshHint()
{
    m_hint->setText(tr("Drop audio file here to transcribe  ·  %1 to record")
                        .arg(m_hotkey->comboLabel()));
}

bool MainWindow::ensureModelReady()
{
    const QString id = m_models->activeModelId();
    if (m_models->isDownloaded(id))
        return true;

    // Opening Settings would raise this app over whatever the user is
    // typing into, so during dictation just say what's wrong.
    if (m_dictating) {
        flashStatus(tr("Model \"%1\" is not downloaded yet.").arg(id));
        return false;
    }

    flashStatus(tr("Model \"%1\" is not downloaded yet. Opening Settings.").arg(id));
    openSettings();
    return m_models->isDownloaded(m_models->activeModelId());
}

void MainWindow::toggleRecording()
{
    if (!m_recorder->isRecording()) {
        const JobGate::Refusal refusal = m_jobs.checkStartRecording();
        if (refusal != JobGate::Refusal::None) {
            m_dictating = false; // this attempt is over; don't leak into the next one
            refuseJob(refusal);
            return;
        }
        if (!ensureModelReady()) {
            m_dictating = false;
            return;
        }
        if (!m_recorder->start()) {
            flashStatus(m_recorder->lastError());
            m_dictating = false;
            return;
        }
        m_recordClock.start();
        m_record->setRecording(true);
        if (m_dictating)
            m_pill->showRecording();
        flashStatus(tr("Recording…"));
    } else {
        AudioRecorder::RawRecording raw = m_recorder->stop();
        m_record->setRecording(false);

        const bool dictated = m_dictating;
        m_dictating = false;

        const int durationSec = int(m_recordClock.elapsed() / 1000);
        if (raw.samples.size() < size_t(raw.captureRate) / 2) { // < 0.5s — accidental tap
            m_pill->hide();
            flashStatus(tr("Recording too short"));
            return;
        }
        if (dictated)
            m_pill->showTranscribing();

        // Denoise/condition/resample is real DSP work (can run well past a
        // frame budget), so it runs off the UI thread. The job holds m_jobs
        // from here to the transcript. No other job can hold it now:
        // recording only starts when idle and drops/Retry are refused
        // while recording, so a stop is never turned away. The one miss
        // is a stop after the window already closed, with nothing to run
        // the job on.
        if (!m_jobs.begin()) {
            m_pill->hide();
            return;
        }
        const bool suppressNoise = QSettings().value(QStringLiteral("suppressNoise"), true).toBool();
        flashStatus(tr("Processing…"));

        QVariantMap job;
        job[QStringLiteral("durationSec")] = durationSec;
        job[QStringLiteral("dictated")] = dictated;
        m_processWatcher.setProperty("job", job);
        m_processWatcher.setFuture(QtConcurrent::run(
            &AudioRecorder::process, std::move(raw), suppressNoise));
    }
}

void MainWindow::onRecordingProcessed()
{
    AudioRecorder::ProcessedRecording processed = m_processWatcher.result();

    const auto props = m_processWatcher.property("job").toMap();
    const int durationSec = props.value(QStringLiteral("durationSec")).toInt();
    const bool dictated = props.value(QStringLiteral("dictated")).toBool();

    // Store the full-quality copy for playback; the model gets 16kHz.
    m_pendingClipAudio = std::move(processed.nativeAudio);
    m_pendingClipRate = processed.nativeRate;
    runTranscription(std::move(processed.transcribeSamples), durationSec, QString(), dictated);
}

void MainWindow::runTranscription(std::vector<float> samples, int durationSec,
                                  const QString &clipId, bool dictated)
{
    const QString id = clipId.isEmpty()
        ? QUuid::createUuid().toString(QUuid::WithoutBraces).left(8)
        : clipId;

    // Audio is a means to the transcript: by default it's discarded once the
    // text exists. Keeping it is opt-in, and only then can a card offer play
    // and re-transcribe.
    if (clipId.isEmpty() && keepAudio()) {
        // Native-rate audio when we have it (fresh recording), else the
        // 16kHz copy (a decoded dropped file).
        if (!m_pendingClipAudio.empty())
            AudioClipStore::save(id, m_pendingClipAudio, m_pendingClipRate);
        else
            AudioClipStore::save(id, samples, AudioUtil::kWhisperRate);
    }
    m_pendingClipAudio.clear();
    m_pendingClipAudio.shrink_to_fit(); // don't hold a 48kHz buffer until the next take

    // Whisper costs time per second of audio, so pauses are pure waste.
    // Trimming happens here rather than in the recorder so re-transcribing a
    // stored clip gets the same benefit.
    const size_t before = samples.size();
    samples = AudioUtil::trimSilence(samples, AudioUtil::kWhisperRate);
    if (samples.size() < before) {
        qInfo() << "[perf] trimmed" << (before - samples.size()) / double(AudioUtil::kWhisperRate)
                << "s of silence";
    }

    const QString modelPath = m_models->localPath(m_models->activeModelId());

    QVariantMap job;
    job[QStringLiteral("clipId")] = id;
    job[QStringLiteral("durationSec")] = durationSec;
    job[QStringLiteral("isRetry")] = !clipId.isEmpty();
    job[QStringLiteral("dictated")] = dictated;
    m_transcribeWatcher.setProperty("job", job);

    flashStatus(tr("Transcribing…"));

    // WhisperEngine is only ever touched from inside this task, and the
    // caller's job holds m_jobs so a second one can't start.
    WhisperEngine *engine = m_engine.get();
    m_transcribeWatcher.setFuture(QtConcurrent::run(
        [engine, modelPath, samples = std::move(samples)]() -> QString {
            if (engine->loadedPath() != modelPath) {
                if (!engine->loadModel(modelPath))
                    return QString();
            }
            return engine->transcribe(samples, QStringLiteral("en"));
        }));
}

void MainWindow::addCard(const Transcript &t, bool atTop)
{
    auto *card = new TranscriptCard(t, this);
    connect(card, &TranscriptCard::deleteRequested, this, &MainWindow::removeTranscript);
    connect(card, &TranscriptCard::copyRequested, this, [this](const QString &id) {
        for (auto *c : std::as_const(m_cards)) {
            if (c->data().id == id) {
                QGuiApplication::clipboard()->setText(c->data().text);
                flashStatus(tr("Copied to clipboard"));
                break;
            }
        }
    });
    connect(card, &TranscriptCard::retryRequested, this, &MainWindow::retranscribe);
    connect(card, &TranscriptCard::playRequested, this, &MainWindow::playClip);

    card->setAudioAvailable(AudioClipStore::exists(t.id));

    const int insertPos = atTop ? 1 : m_listLayout->count() - 1; // slot 0 is the empty state
    m_listLayout->insertWidget(insertPos, card);
    card->show();
    atTop ? m_cards.prepend(card) : m_cards.append(card);

    // New transcripts land at the top, so bring the list back up to show
    // them without the user reaching for a (now invisible) scrollbar.
    if (atTop && m_scroll)
        m_scroll->verticalScrollBar()->setValue(0);

    refreshEmptyState();
}

void MainWindow::playClip(const QString &id)
{
    if (!AudioClipStore::exists(id)) {
        flashStatus(tr("No audio kept for this transcript"));
        return;
    }
    m_player->stop();
    m_player->setSource(QUrl::fromLocalFile(AudioClipStore::path(id)));
    m_player->play();
}

void MainWindow::retranscribe(const QString &id)
{
    const JobGate::Refusal refusal = m_jobs.checkStartFileJob(m_recorder->isRecording());
    if (refusal != JobGate::Refusal::None) {
        refuseJob(refusal);
        return;
    }
    if (!ensureModelReady())
        return;

    int clipRate = AudioUtil::kWhisperRate;
    std::vector<float> samples = AudioClipStore::load(id, &clipRate);
    if (samples.empty()) {
        flashStatus(tr("No audio kept for this transcript"));
        return;
    }
    if (clipRate != AudioUtil::kWhisperRate)
        samples = AudioUtil::resample(std::move(samples), clipRate, AudioUtil::kWhisperRate);

    int durationSec = 0;
    for (auto *card : std::as_const(m_cards)) {
        if (card->data().id == id) {
            durationSec = card->data().durationSec;
            break;
        }
    }
    // ensureModelReady() can run Settings modally, so check again.
    if (!m_jobs.begin()) {
        refuseJob(JobGate::Refusal::Busy);
        return;
    }
    runTranscription(std::move(samples), durationSec, id, /*dictated=*/false);
}

void MainWindow::removeTranscript(const QString &id)
{
    for (int i = 0; i < m_cards.size(); ++i) {
        if (m_cards[i]->data().id == id) {
            m_cards[i]->deleteLater();
            m_cards.removeAt(i);
            break;
        }
    }
    AudioClipStore::remove(id);
    persist();
    refreshEmptyState();
    flashStatus(tr("Deleted"));
}

void MainWindow::persist()
{
    QList<Transcript> list;
    list.reserve(m_cards.size());
    for (auto *card : std::as_const(m_cards))
        list.append(card->data());
    if (!TranscriptStore::save(list))
        flashStatus(tr("Couldn't save history"));
}

void MainWindow::applyFilter(const QString &needle)
{
    for (auto *card : std::as_const(m_cards))
        card->setVisible(card->matches(needle));
    refreshEmptyState();
}

void MainWindow::refreshEmptyState()
{
    if (m_cards.isEmpty()) {
        m_emptyLabel->setText(tr("Nothing transcribed yet\n\nPress record, or use your shortcut\nfrom anywhere"));
        m_emptyState->setVisible(true);
        return;
    }

    // A search that hides every card would otherwise leave a blank list
    // that looks the same as a broken window.
    const bool anyShown = std::any_of(m_cards.cbegin(), m_cards.cend(),
                                      [](const TranscriptCard *card) { return !card->isHidden(); });
    if (!anyShown)
        m_emptyLabel->setText(tr("No transcripts match \"%1\"").arg(m_search->text()));
    m_emptyState->setVisible(!anyShown);
}

void MainWindow::flashStatus(const QString &message)
{
    m_status->setText(message);
    m_statusTimer->start(3000);
}

void MainWindow::refuseJob(JobGate::Refusal why)
{
    const bool preloading = m_preloadWatcher.isRunning();
    switch (why) {
    case JobGate::Refusal::Busy:
        flashStatus(preloading ? tr("Model still loading…")
                               : tr("Still transcribing, try again when it's done…"));
        break;
    case JobGate::Refusal::Recording:
        flashStatus(tr("Stop the recording first"));
        break;
    case JobGate::Refusal::Closing:
        flashStatus(preloading ? tr("Model still loading, then closing…")
                               : tr("Finishing the current transcription, then closing…"));
        break;
    case JobGate::Refusal::None:
        break;
    }
}

void MainWindow::endJob()
{
    if (m_jobs.finish())
        QTimer::singleShot(0, this, &QWidget::close); // close was deferred for this job
}

void MainWindow::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Space && !m_search->hasFocus()) {
        // Holding Space sends auto-repeat presses; only the first one toggles.
        if (!event->isAutoRepeat())
            toggleRecording();
        return;
    }
    QMainWindow::keyPressEvent(event);
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent *event)
{
    const auto urls = event->mimeData()->urls();
    if (urls.isEmpty() || !urls.first().isLocalFile())
        return;
    const JobGate::Refusal refusal = m_jobs.checkStartFileJob(m_recorder->isRecording());
    if (refusal != JobGate::Refusal::None) {
        refuseJob(refusal);
        return;
    }
    if (!ensureModelReady())
        return;
    // ensureModelReady() can run Settings modally, so check again.
    if (!m_jobs.begin()) {
        refuseJob(JobGate::Refusal::Busy);
        return;
    }

    flashStatus(tr("Decoding %1…").arg(urls.first().fileName()));

    // The job holds m_jobs through decoding too, not just the whisper pass.
    auto *decoder = new AudioFileDecoder(urls.first().toLocalFile(), this);
    connect(decoder, &AudioFileDecoder::finished, this,
            [this, decoder](std::vector<float> samples, const QString &error) {
                // QAudioDecoder can report an error and then finish too;
                // this job must only end once.
                disconnect(decoder, nullptr, this, nullptr);
                if (!error.isEmpty() || samples.empty()) {
                    flashStatus(tr("Could not decode file: %1").arg(error));
                    endJob();
                    return;
                }
                const int durationSec = int(samples.size() / 16000);
                runTranscription(std::move(samples), durationSec, QString(), /*dictated=*/false);
            });
    decoder->start();
}
