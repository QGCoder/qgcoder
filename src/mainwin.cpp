/// \file
/// \see MainWindow

#include "mainwin.h"
#include "ui_mainwin.h"

#include <QCloseEvent>
#include <QDebug>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileDialog>
#include <QLabel>
#include <QProcess>
#include <QStandardPaths>
#include <QStatusBar>
#include <QStyle>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QUrl>

using namespace Qt::StringLiterals;

MainWindow::MainWindow(QWidget *parent, bool fileMode, const QString &fileName)
    : QMainWindow(parent)
    , openFile(fileName)
    , bFileMode(fileMode)
    , ui(std::make_unique<Ui::MainWindow>())
{
    setAttribute(Qt::WA_QuitOnClose);

    ui->setupUi(this);

    view = new View(this);
    setCentralWidget(view);

    fpsLabel = new QLabel(this);
    fpsLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    fpsLabel->setMinimumWidth(80);
    statusBar()->addPermanentWidget(fpsLabel);

    progressBar = new QProgressBar(this);
    progressBar->setMaximumWidth(120);
    progressBar->setTextVisible(false);
    progressBar->setRange(0, 0);
    progressBar->hide();
    statusBar()->addPermanentWidget(progressBar);

#if QT_CONFIG(process)
    commandProcess = new QProcess(this);
    commandProcess->setProcessChannelMode(QProcess::SeparateChannels);
#endif

    createG2mWorker();
    setupConnections();

    gPlayer = new g2m::GPlayer();
    gPlayer->setParent(this);
    playbackTimer = new QTimer(this);
    playbackTimer->setInterval(33); // ~30 frames per second

    // standard media icons, no extra image files needed
    ui->action_Playback_Play->setIcon(style()->standardIcon(QStyle::SP_MediaPlay));
    ui->action_Playback_Pause->setIcon(style()->standardIcon(QStyle::SP_MediaPause));
    ui->action_Playback_Stop->setIcon(style()->standardIcon(QStyle::SP_MediaStop));

    // view preset icons from the standard style
    ui->action_View_Top->setIcon(style()->standardIcon(QStyle::SP_ArrowUp));
    ui->action_View_Front->setIcon(style()->standardIcon(QStyle::SP_ArrowDown));
    ui->action_View_Right->setIcon(style()->standardIcon(QStyle::SP_ArrowRight));
    ui->action_View_Iso->setIcon(style()->standardIcon(QStyle::SP_CommandLink));
    ui->action_View_Reset->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));

    // feed the finished tool path to the player and to every view so that
    // the 4-way split shows the same geometry in all panes.
    // clear() drops the previous file's canon lines so playback always runs
    // on the freshly loaded program, never on a mix of old and new.
    connect(g2mWorker, &g2m::G2mWorker::signalCanonLines,
            this, [this](const QVector<g2m::canonLine *> &lines) {
                gPlayer->clear();
                for (g2m::canonLine *l : lines)
                    gPlayer->appendCanonLine(l);
                updatePlaybackButtons();
                syncViewPaths();
            });

    // show the moving tool and paint the already-traversed path in pink
    // (LinuxCNC Axis style) in every active 3D view.
    connect(gPlayer, &g2m::GPlayer::signalToolPosition,
            this, [this](double x, double y, double z, int, int, double) {
                if (m_splitView) {
                    for (int i = 0; i < 4; ++i) {
                        m_views[i]->setToolPosition(x, y, z);
                        m_views[i]->addTraversedPoint(x, y, z);
                    }
                } else {
                    view->setToolPosition(x, y, z);
                    view->addTraversedPoint(x, y, z);
                }
            }, Qt::QueuedConnection);

    // report progress in the status bar
    connect(gPlayer, &g2m::GPlayer::signalProgress,
            this, [this](int p, int, double t, bool) {
                statusBar()->showMessage(
                    tr("Playback: %1% (%2 s)").arg(p).arg(t, 0, 'f', 2), 2000);
            });

    connect(playbackTimer, &QTimer::timeout, this, &MainWindow::playbackStep);

    // catch Tab key presses globally: child widgets (the View, toolbars,
    // docks) consume key events before MainWindow::keyPressEvent() sees them,
    // so an application-wide event filter is the reliable way to toggle split
    // view on Tab.
    qApp->installEventFilter(this);

    // create the 4 split views up front (hidden until split mode is activated)
    for (int i = 0; i < 4; ++i) {
        m_views[i] = new View(this);
        m_views[i]->hide();
        setupViewOrientation(m_views[i], i);
    }
    // all views share the same fps label
    for (int i = 0; i < 4; ++i) {
        connect(m_views[i], &View::fpsChanged,
                this, [this](double fps) {
                    fpsLabel->setText(tr("%1 fps").arg(fps, 0, 'f', 1));
                });
    }

    home_dir = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    if (!home_dir.endsWith(u'/'))
        home_dir += u'/';

    loadSettings();
    applyFontSize();
    updateSaveActions();

#if !QT_CONFIG(process)
    // the command pane runs a shell pipeline, and there is no shell to run it
    // in here, so the window is always laid out for viewing a file
    bFileMode = true;
#endif

    const bool commandMode = !bFileMode;
    ui->dockWidget->setHidden(bFileMode);
    ui->dockWidget_2->setHidden(bFileMode);

    if (commandMode) {
        connect(ui->command, &QPlainTextEdit::textChanged, this, &MainWindow::changedCommand);
        QTimer::singleShot(0, this, &MainWindow::loadSettingsCommand);
    } else {
        QTimer::singleShot(0, this, &MainWindow::loadGCodeFile);
    }
}

MainWindow::~MainWindow()
{
    if (g2mThread) { // null where the worker runs in the main thread
        g2mThread->quit();
        g2mThread->wait();
    }
}

/// Wires the menu, the worker and the command process to their slots. Called
/// once from the constructor.
void MainWindow::setupConnections()
{
    connect(ui->gcode, &QPlainTextEdit::textChanged, this, &MainWindow::changedGcode);

    connect(view, &View::fpsChanged, this, [this](double fps) {
        fpsLabel->setText(tr("%1 fps").arg(fps, 0, 'f', 1));
    });

    connect(ui->action_Quit, &QAction::triggered, this, &MainWindow::close);
    connect(ui->action_showFullScreen, &QAction::triggered, this, &MainWindow::toggleFullScreen);
    connect(ui->action_Open, &QAction::triggered, this, &MainWindow::onOpenFile);
    connect(ui->action_Save, &QAction::triggered, this, &MainWindow::onSave);
    connect(ui->action_Save_As, &QAction::triggered, this, &MainWindow::onSaveAs);
    connect(ui->action_Settings, &QAction::triggered, this, [this] { onSettings(); });

    connect(ui->action_AutoZoom, &QAction::triggered, this, &MainWindow::toggleAutoZoom);
    connect(ui->actionZoom_In, &QAction::triggered, this, &MainWindow::zoomIn);
    connect(ui->actionZoom_out, &QAction::triggered, this, &MainWindow::zoomOut);
    connect(ui->action_Issues, &QAction::triggered, this, &MainWindow::helpIssues);
    connect(ui->action_Chat, &QAction::triggered, this, &MainWindow::helpChat);

    connect(ui->action_Playback_Play, &QAction::triggered, this, &MainWindow::playbackPlay);
    connect(ui->action_Playback_Pause, &QAction::triggered, this, &MainWindow::playbackPause);
    connect(ui->action_Playback_Stop, &QAction::triggered, this, &MainWindow::playbackStop);

    connect(ui->action_Demo_Circle, &QAction::triggered,
            this, [this] { loadDemoResource(u":/doc/demos/circle.ngc"_s); });
    connect(ui->action_Demo_Square, &QAction::triggered,
            this, [this] { loadDemoResource(u":/doc/demos/square.ngc"_s); });
    connect(ui->action_Demo_Drill, &QAction::triggered,
            this, [this] { loadDemoResource(u":/doc/demos/drill.ngc"_s); });
    connect(ui->action_Demo_Helix, &QAction::triggered,
            this, [this] { loadDemoResource(u":/doc/demos/helix.ngc"_s); });
    connect(ui->action_Demo_Thread, &QAction::triggered,
            this, [this] { loadDemoResource(u":/doc/demos/thread.ngc"_s); });
    connect(ui->action_Demo_Text, &QAction::triggered,
            this, [this] { loadDemoResource(u":/doc/demos/text.ngc"_s); });
    connect(ui->action_Demo_Demo, &QAction::triggered,
            this, [this] { loadDemoResource(u":/doc/demos/demo.ngc"_s); });

    connect(ui->action_View_Top, &QAction::triggered, this, [this] {
        view->setTopView();  syncViewPaths();
    });
    connect(ui->action_View_Front, &QAction::triggered, this, [this] {
        view->setFrontView(); syncViewPaths();
    });
    connect(ui->action_View_Right, &QAction::triggered, this, [this] {
        view->setRightView(); syncViewPaths();
    });
    connect(ui->action_View_Iso, &QAction::triggered, this, [this] {
        view->setIsoView(); syncViewPaths();
    });
    connect(ui->action_View_Reset, &QAction::triggered, this, [this] {
        view->resetCamView(); syncViewPaths();
    });

#if QT_CONFIG(process)
    connect(commandProcess, &QProcess::finished, this, [this](int, QProcess::ExitStatus) {
        if (commandPending) {
            runCommand();
            return;
        }
        // setPlainText emits textChanged, which is already wired to
        // changedGcode() - scheduling an interpreter run here would do it twice.
        ui->gcode->setPlainText(QString::fromUtf8(commandProcess->readAllStandardOutput()));
        ui->stderror->setPlainText(QString::fromUtf8(commandProcess->readAllStandardError()));
    });

    connect(commandProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::Crashed) // that is what the timeout looks like
            return;
        ui->stderror->setPlainText(commandProcess->errorString());
    });
#endif
}

/// Creates the interpreter worker and moves it onto its own thread, so a long
/// interpretation never blocks the window. Everything crossing the boundary
/// goes through queued connections.
void MainWindow::createG2mWorker()
{
#if QT_CONFIG(thread)
    g2mThread = new QThread(this);
    g2mWorker = new g2m::G2mWorker();
    g2mWorker->moveToThread(g2mThread);

    connect(g2mThread, &QThread::finished, g2mWorker, &QObject::deleteLater);
#else
    // A single-threaded build (Emscripten) has no second thread to move the
    // worker into, so it lives in the main one. The queued connections below
    // still do their job - they just come back round the only event loop
    // there is, which keeps the window painting between the two halves of an
    // interpreter run even though the run itself now blocks it.
    g2mWorker = new g2m::G2mWorker(this);
#endif

    connect(this, &MainWindow::setGcodeFile, g2mWorker, &g2m::G2mWorker::setFile, Qt::QueuedConnection);
    connect(this, &MainWindow::setToolTable, g2mWorker, &g2m::G2mWorker::setToolTable, Qt::QueuedConnection);
    connect(this, &MainWindow::interpret, g2mWorker, &g2m::G2mWorker::process,
            static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::UniqueConnection));

    connect(g2mWorker, &g2m::G2mWorker::signalNCend, view, &View::refresh, Qt::QueuedConnection);
    connect(g2mWorker, &g2m::G2mWorker::signalError, view, &View::refresh, Qt::QueuedConnection);
    connect(g2mWorker, &g2m::G2mWorker::signalCanonLines, view, &View::setCanonLines, Qt::QueuedConnection);
    connect(g2mWorker, &g2m::G2mWorker::debugMessage, this,
            [](const QString &msg) { qDebug() << "G2M:" << msg; });
    connect(g2mWorker, &g2m::G2mWorker::signalNCend, this, &MainWindow::hideProgressBar);
    connect(g2mWorker, &g2m::G2mWorker::signalError, this, &MainWindow::hideProgressBar);
    connect(g2mWorker, &g2m::G2mWorker::signalCanonLines, this, &MainWindow::hideProgressBar);
    connect(g2mWorker, &g2m::G2mWorker::signalError, this,
            [this](const QString &msg) { ui->stderror->setPlainText(msg); });

#if QT_CONFIG(thread)
    connect(g2mThread, &QThread::finished, this, &MainWindow::hideProgressBar);

    // Start it here: interpret() and the other worker slots are queued
    // connections, so anything emitted before the thread runs would just sit in
    // its event queue.
    g2mThread->start();
#endif
}

// ---------------------------------------------------------------------------
// view
// ---------------------------------------------------------------------------

/// Follows the menu item: with auto-zoom on, the view reframes itself
/// whenever the tool path changes.
void MainWindow::toggleAutoZoom()
{
    view->setAutoZoom(ui->action_AutoZoom->isChecked());
}

/// Follows the menu item between maximised and normal.
void MainWindow::toggleFullScreen()
{
    if (ui->action_showFullScreen->isChecked())
        showMaximized();
    else
        showNormal();
}

/// Makes the text panes one point larger.
void MainWindow::zoomIn()
{
    ++fontSize;
    applyFontSize();
}

/// Makes the text panes one point smaller, stopping at 1pt.
void MainWindow::zoomOut()
{
    fontSize = qMax(1, fontSize - 1);
    applyFontSize();
}

/// Re-applies the window style sheet, which carries the current font size
/// along with the colour scheme.
/// Re-applies the window style sheet, which carries the current font size
/// along with the colour scheme. font-weight: bold (not the "font: bold"
/// shorthand) so that font-family: "Courier" is preserved - Courier is a
/// monospace font so every character has the same width.
void MainWindow::applyFontSize()
{
    setStyleSheet(u"QWidget { font-size: %1pt; font-family: \"Courier\"; "
                  "background-color: #00003B; color: #FFA700; font-weight: bold }"_s
                      .arg(fontSize));
}

// ---------------------------------------------------------------------------
// the command pane
// ---------------------------------------------------------------------------

/// The command pane was edited: there is no longer a file behind the editor,
/// so forget it and re-run the pipeline.
void MainWindow::changedCommand()
{
    openFile.clear();
    setWindowTitle(u"QGCoder :- "_s);
    updateSaveActions();
    runCommand();
}

/// Run the command pane through a shell, asynchronously - a blocking
/// waitForFinished() here froze the whole window for as long as the pipeline
/// took. The script goes in on stdin, so there is no temporary file to create,
/// make executable and race someone else for.
void MainWindow::runCommand()
{
#if !QT_CONFIG(process)
    return; // no shell here; the command pane is hidden anyway
#else
    if (commandProcess->state() != QProcess::NotRunning) {
        // a newer edit supersedes the run in flight
        commandPending = true;
        commandProcess->kill();
        return;
    }

    commandPending = false;
    commandProcess->start(u"timeout"_s, {u"1"_s, u"bash"_s, u"-s"_s});
    commandProcess->write(ui->command->toPlainText().toUtf8());
    commandProcess->closeWriteChannel();
#endif
}

// ---------------------------------------------------------------------------
// the g-code pane
// ---------------------------------------------------------------------------

/// The g-code pane was edited: write it to the scratch file and ask the
/// worker to interpret it again. Does nothing while a file is being loaded.
void MainWindow::changedGcode()
{
    // openInBrowser() fires textChanged as it fills the editor, and
    // interpreting a half-loaded file would only be thrown away.
    if (bLoading)
        return;

    if (ui->gcode->toPlainText().isEmpty()) {
        view->clear();
        ui->stderror->clear();
        return;
    }

    QFile f(gcodefile);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        return;

    QTextStream out(&f);
    out << ui->gcode->toPlainText();
    f.close();

    view->clear();

    emit setToolTable(tooltable);
    emit setGcodeFile(gcodefile);
    showProgressBar();
    emit interpret();
}

/// Opens the file named on the command line, or under Emscripten the sample
/// compiled into the resources, since a browser has no command line.
void MainWindow::loadGCodeFile()
{
#ifdef Q_OS_WASM
    // There is no command line in a browser to have named a file on, so fall
    // back to the sample compiled into the resources rather than opening on an
    // empty window. It has to be copied out first: the interpreter reads its
    // input through stdio, which knows nothing about qrc paths.
    if (openFile.isEmpty()) {
        const QString path = QDir::tempPath() + "/demo.ngc"_L1;
        if (QFile::exists(path) || QFile::copy(u":/doc/demo.ngc"_s, path)) {
            // a file copied out of the resources is read-only, and the editor
            // is meant to be able to save over this one
            QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            openFile = path;
        }
    }
#endif

    if (openFile.isEmpty())
        return;
    if (openInViewer(openFile) == 0)
        openInBrowser(openFile);
}

/// Loads a demo g-code file from the resources. The interpreter reads through
/// stdio and knows nothing about qrc paths, so the file is copied to a temp
/// location first, exactly as the WASM startup does with its sample.
/// \param resourcePath the qrc path of the .ngc file to load
void MainWindow::loadDemoResource(const QString &resourcePath)
{
    const QString fileName = QFileInfo(resourcePath).fileName();
    const QString path = QDir::tempPath() + u'/' + fileName;
    if (!QFile::exists(path) && !QFile::copy(resourcePath, path)) {
        ui->statusbar->showMessage(tr("Error loading demo %1").arg(fileName), 5000);
        return;
    }
    // a file copied out of the resources is read-only, and the editor is
    // meant to be able to save over this one
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    openFile = path;
    if (openInViewer(openFile) == 0)
        openInBrowser(openFile);
}

/// Start playback of the loaded tool path from the beginning.
void MainWindow::playbackPlay()
{
    if (!gPlayer)
        return;
    playbackActive = true;
    playbackPaused = false;
    playbackTimer->start();
    gPlayer->play();
    updatePlaybackButtons();
}

/// Toggle pause/resume of the playback animation.
/// When playing, pauses; when paused, resumes from the same position.
void MainWindow::playbackPause()
{
    if (!gPlayer)
        return;
    if (playbackActive) {
        // currently playing: pause
        playbackActive = false;
        playbackPaused = true;
        playbackTimer->stop();
        gPlayer->pause();
    } else if (playbackPaused) {
        // currently paused: resume from where it left off
        playbackActive = true;
        playbackPaused = false;
        playbackTimer->start();
        gPlayer->play(); // play_flag is false after pause, so this restarts the step loop
    }
    updatePlaybackButtons();
}

/// Stop playback and reset to the start of the program.
void MainWindow::playbackStop()
{
    if (!gPlayer)
        return;
    playbackActive = false;
    playbackPaused = false;
    playbackTimer->stop();
    gPlayer->stop();
    if (m_splitView) {
        for (int i = 0; i < 4; ++i)
            m_views[i]->clearToolPosition();
    } else {
        view->clearToolPosition();
    }
    statusBar()->clearMessage();
    updatePlaybackButtons();
}

/// Advance playback by one step; called by m_playbackTimer while playing.
void MainWindow::playbackStep()
{
    if (!gPlayer || !playbackActive)
        return;
    gPlayer->slotRequestMove();
}

/// Re-enable/disable the playback buttons to match the current state.
/// The Pause button toggles between "Pause" (playing) and "Resume" (paused).
void MainWindow::updatePlaybackButtons()
{
    const bool playing = playbackActive;
    const bool paused = playbackPaused;
    const bool stopped = !playing && !paused;

    ui->action_Playback_Play->setEnabled(stopped);
    ui->action_Playback_Pause->setEnabled(playing || paused);
    ui->action_Playback_Stop->setEnabled(playing || paused);

    if (playing) {
        ui->action_Playback_Pause->setText(tr("&Pause"));
        ui->action_Playback_Pause->setIcon(style()->standardIcon(QStyle::SP_MediaPause));
    } else if (paused) {
        ui->action_Playback_Pause->setText(tr("&Resume"));
        ui->action_Playback_Pause->setIcon(style()->standardIcon(QStyle::SP_MediaPlay));
    } else {
        ui->action_Playback_Pause->setText(tr("&Pause"));
        ui->action_Playback_Pause->setIcon(style()->standardIcon(QStyle::SP_MediaPause));
    }
}

/// Toggle between a single 3D view and a 4-way split view (top, front,
/// right, isometric) like popular CAD programs. Press Tab to switch.
void MainWindow::toggleSplitView()
{
    m_splitView = !m_splitView;

    if (m_splitView) {
        // build a 2x2 grid of 4 views (create the container once)
        if (!viewContainer) {
            viewContainer = new QWidget(this);
            auto *layout = new QGridLayout(viewContainer);
            layout->setContentsMargins(0, 0, 0, 0);
            layout->setSpacing(2);
            for (int i = 0; i < 4; ++i)
                layout->addWidget(m_views[i], i / 2, i % 2);
        }
        for (int i = 0; i < 4; ++i)
            m_views[i]->show();
        setCentralWidget(viewContainer);
    } else {
        // back to a single view
        for (int i = 0; i < 4; ++i)
            m_views[i]->hide();
        setCentralWidget(view);
        view->show();
        view->resetCamView();
    }
    syncViewPaths();
}

/// Give one view in the split layout a standard orientation:
/// 0 = top, 1 = front, 2 = right, 3 = iso.
void MainWindow::setupViewOrientation(View *v, int index)
{
    switch (index) {
    case 0: v->setTopView();    break;
    case 1: v->setFrontView();  break;
    case 2: v->setRightView();  break;
    case 3: v->setIsoView();    break;
    }
}

/// Broadcast the current tool path to every active view so all 4 split
/// panes show the same geometry.
void MainWindow::syncViewPaths()
{
    if (m_splitView) {
        for (int i = 0; i < 4; ++i)
            m_views[i]->refresh();
    } else if (view) {
        view->refresh();
    }
}

/// Tab toggles the 4-way split view.
/// Installed as an application-wide event filter so Tab is caught before
/// child widgets (the View, toolbars, docks) consume it.
bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::KeyPress) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        if (keyEvent->key() == Qt::Key_Tab) {
            toggleSplitView();
            return true; // event consumed
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

/// File / Open. The desktop build asks for a path; the browser build takes
/// the contents from the browser's own dialog and drops them into the
/// in-memory file system first.
void MainWindow::onOpenFile()
{
#ifdef Q_OS_WASM
    // The browser hands us the contents rather than a path, and does it
    // asynchronously - there is no nested event loop to wait in. Drop what
    // comes back into the virtual file system so the rest of the code below
    // has the file it expects.
    QFileDialog::getOpenFileContent(
        tr("GCode Files (*.ngc *.nc *.gcode);; All files (*.*)"),
        [this](const QString &name, const QByteArray &content) {
            if (name.isEmpty())
                return;
            const QString path = QDir::tempPath() + u'/' + QFileInfo(name).fileName();
            QFile f(path);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                ui->statusbar->showMessage(tr("Error loading file %1").arg(name), 5000);
                return;
            }
            f.write(content);
            f.close();
            if (openInViewer(path) == 0)
                openInBrowser(path);
        },
        this);
#else
    const QString filename =
        QFileDialog::getOpenFileName(this, tr("Open G-code"), home_dir + "machinekit"_L1,
                                     tr("GCode Files (*.ngc *.nc *.gcode);; All files (*.*)"));
    if (filename.isEmpty())
        return;
    if (openInViewer(filename) == 0)
        openInBrowser(filename);
#endif
}

/// Copies a file to the scratch file the interpreter reads and starts a run.
/// \param filename the g-code file to interpret
/// \returns 0 when the run was started, -1 when either file could not be opened
int MainWindow::openInViewer(const QString &filename)
{
    // loading a new file abandons any playback in progress
    playbackStop();

    QFile fin(filename);
    QFile fout(gcodefile);

    if (!fin.open(QFile::ReadOnly | QFile::Text)
        || !fout.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        return -1;

    QTextStream ints(&fin);
    QTextStream outts(&fout);
    while (!ints.atEnd())
        outts << ints.readLine() << '\n';
    fin.close();
    fout.close();

    // clear every active view (all 4 in split mode)
    if (m_splitView) {
        for (int i = 0; i < 4; ++i)
            m_views[i]->clear();
    } else {
        view->clear();
    }

    emit setToolTable(tooltable);
    emit setGcodeFile(gcodefile);
    showProgressBar();
    emit interpret();

    return 0;
}

/// Loads a file into the editor pane and adopts it as the open one.
/// \param filename the file to read
void MainWindow::openInBrowser(const QString &filename)
{
    QFile file(filename);
    if (!file.open(QFile::ReadOnly | QFile::Text)) {
        ui->statusbar->showMessage(tr("Error loading file %1").arg(filename), 5000);
        return;
    }

    ui->statusbar->showMessage(tr("Loading file %1").arg(filename), 5000);

    bLoading = true;
    ui->gcode->clear();
    ui->stderror->clear();

    // Straight into the document, rather than a line at a time through
    // QGCodeEditor::appendNewPlainText(). That helper was doing two things we
    // cannot live with once the file can be saved again:
    //
    //  * it reformats every line on the way in - upper-cases it, drops N word
    //    numbers, respaces the words and pushes a trailing comment onto a line
    //    of its own - so opening a file and saving it rewrote it;
    //  * past its first 200 lines it parks the rest in a private buffer that
    //    it only feeds into the document as the cursor moves, so the document
    //    held a prefix of the file and saving truncated everything after it.
    //
    // The editor still highlights the syntax; it just no longer edits the file
    // behind the user's back.
    QTextStream ts(&file);
    ui->gcode->setPlainText(ts.readAll());
    bLoading = false;
    file.close();

    setWindowTitle(u"QGCoder :- "_s + filename);

    openFile = filename;
    updateSaveActions();
}

/// Save over the file the editor is showing.
void MainWindow::onSave()
{
#ifdef Q_OS_WASM
    // The file system here is the one Emscripten keeps in memory, so writing
    // back to the open file would leave the result somewhere the user cannot
    // get at. Hand it to the browser's download machinery instead.
    onSaveAs();
#else
    // Nothing loaded - the command pane feeds the editor, or this is a fresh
    // window - so there is no path to write to yet. Ask for one.
    if (openFile.isEmpty()) {
        onSaveAs();
        return;
    }

    saveInBrowser(openFile);
#endif
}

/// File / Save As. The desktop build asks where to write; the browser build
/// hands the bytes to the download machinery under a suggested name.
void MainWindow::onSaveAs()
{
#ifdef Q_OS_WASM
    // "Save as" in a browser means handing the bytes to the download machinery
    // under a suggested name; where they end up is the browser's business.
    const QString hint = openFile.isEmpty() ? u"untitled.ngc"_s : QFileInfo(openFile).fileName();
    QFileDialog::saveFileContent(ui->gcode->toPlainText().toUtf8(), hint, this);
#else
    const QString fileName =
        QFileDialog::getSaveFileName(this, tr("Save G-code (As)"), openFile,
                                     tr("G-code Files (*.ngc *.nc *.gcode);; All files (*.*)"));
    if (!fileName.isEmpty())
        saveInBrowser(fileName);
#endif
}

/// Writes the editor pane to a file and adopts it as the open one, so the
/// title, the save actions and the next plain save all follow.
/// \param filename where to write
/// \returns 0 on success, -1 when the file could not be opened
int MainWindow::saveInBrowser(const QString &filename)
{
    QFile file(filename);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        ui->statusbar->showMessage(tr("Error saving file %1").arg(filename), 5000);
        return -1;
    }

    // A text file ends with a newline, and the editor's last block has none -
    // so a file that had one lost it every time it was saved.
    QString text = ui->gcode->toPlainText();
    if (!text.isEmpty() && !text.endsWith(u'\n'))
        text += u'\n';

    QTextStream out(&file);
    out << text;
    file.close();

    ui->statusbar->showMessage(tr("Saved %1").arg(filename), 5000);
    setWindowTitle(u"QGCoder :- "_s + filename);

    // "Save as" used to leave openFile on the file that had been *opened*, so
    // the title named one file and the next save wrote to another.
    openFile = filename;
    updateSaveActions();
    return 0;
}

/// Both save actions name the file they would write to, so they have to be
/// re-labelled whenever that changes.
void MainWindow::updateSaveActions()
{
    if (openFile.isEmpty()) {
        ui->action_Save->setText(tr("&Save"));
        ui->action_Save_As->setText(tr("&Save &As..."));
        return;
    }

    const QString name = QFileInfo(openFile).fileName();
    ui->action_Save->setText(tr("&Save \"%1\"").arg(name));
    ui->action_Save_As->setText(tr("&Save \"%1\" &As...").arg(name));
}

// ---------------------------------------------------------------------------
// settings
// ---------------------------------------------------------------------------

/// Restores geometry, the view options, the font size and the two paths.
/// A fresh install has neither path set; rather than block on the settings
/// dialog at every start, a scratch file and the stock tool table are used.
void MainWindow::loadSettings()
{
    settings.beginGroup(u"gui"_s);

    restoreGeometry(settings.value(u"geometry"_s, saveGeometry()).toByteArray());
    restoreState(settings.value(u"state"_s, saveState()).toByteArray());
    move(settings.value(u"pos"_s, pos()).toPoint());
    resize(settings.value(u"size"_s, size()).toSize());

    const bool maximized = settings.value(u"maximized"_s, isMaximized()).toBool();
    if (maximized)
        showMaximized();
    ui->action_showFullScreen->setChecked(maximized);

    const bool autoZoom = settings.value(u"autoZoom"_s, view->autoZoom()).toBool();
    view->setAutoZoom(autoZoom);
    ui->action_AutoZoom->setChecked(autoZoom);

    fontSize = settings.value(u"fontsize"_s, 12).toInt();

    tooltable = settings.value(u"tooltable"_s).toString();
    gcodefile = settings.value(u"gcodefile"_s).toString();

    settings.endGroup();

    // A fresh install has neither of these configured, and blocking on the
    // settings dialog every start would be hostile. Fall back to the temp
    // directory until they are set: a scratch file for the editor's g-code,
    // and the stock LinuxCNC millimetre tool table written out for the
    // interpreter. A .tbl that already exists is left alone, so a user-edited
    // default table survives.
    if (gcodefile.isEmpty())
        gcodefile = QDir::tempPath() + "/qgcoder-scratch.ngc"_L1;
    if (tooltable.isEmpty())
        tooltable = defaultToolTable();
}

/// Restores the command pane's contents, falling back to an example pipeline.
void MainWindow::loadSettingsCommand()
{
    settings.beginGroup(u"gui"_s);
    ui->command->document()->setPlainText(
        settings.value(u"command"_s, u"/bin/echo -en 'Hello, World!' | hf2gcode"_s).toString());
    settings.endGroup();
}

/// Writes geometry, the view options, the font size, the two paths and the
/// command pane back to QSettings.
void MainWindow::saveSettings()
{
    settings.beginGroup(u"gui"_s);

    settings.setValue(u"geometry"_s, saveGeometry());
    settings.setValue(u"state"_s, saveState());
    settings.setValue(u"maximized"_s, isMaximized());

    if (!isMaximized()) {
        settings.setValue(u"pos"_s, pos());
        settings.setValue(u"size"_s, size());
    }

    settings.setValue(u"command"_s, ui->command->toPlainText());
    settings.setValue(u"autoZoom"_s, ui->action_AutoZoom->isChecked());
    settings.setValue(u"fontsize"_s, fontSize);
    settings.setValue(u"tooltable"_s, tooltable);
    settings.setValue(u"gcodefile"_s, gcodefile);

    settings.endGroup();
}

/// Write the stock LinuxCNC millimetre tool table out to a temporary .tbl so a
/// fresh install runs without the settings dialog. A file that already exists
/// is left alone (a user-edited default table should survive); an empty return
/// means it could not be created, and the interpreter falls back to its own
/// built-in copy of the same tools.
/// \returns the path to the tool table, or an empty string on failure
QString MainWindow::defaultToolTable()
{
    static const char *const lines[] = {
        "# qgcoder default tool table (LinuxCNC format, units: mm)\n",
        "T1 P1 Z0.000000 D6.000000 ; 6mm end mill\n",
        "T2 P2 Z0.000000 D3.000000 ; 3mm end mill\n",
        "T3 P3 Z0.000000 D1.500000 ; 1.5mm end mill\n",
        "T4 P4 Z0.000000 D8.000000 ; 8mm end mill\n",
        "T5 P5 Z0.000000 D2.000000 ; 2mm end mill\n",
    };

    const QString path = QDir::tempPath() + "/qgcoder-default.tbl"_L1;
    if (QFile::exists(path))
        return path;

    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        return {};

    QTextStream out(&f);
    for (const char *line : lines)
        out << line;
    f.close();
    return path;
}

/// Shows the settings dialog and takes the two paths from it if accepted.
/// The browser build has no nested event loop to run it in, so it opens the
/// dialog and collects the values from its accepted signal instead.
/// \returns 0 once a scratch g-code file is set, 1 while it is still empty
int MainWindow::onSettings()
{
#ifdef Q_OS_WASM
    // exec() would spin a nested event loop; open() shows the dialog and
    // returns, so the values have to be collected when it is accepted.
    auto *dlg = new SettingsDialog(this, home_dir);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setValues(tooltable, gcodefile);
    connect(dlg, &QDialog::accepted, this, [this, dlg] {
        tooltable = dlg->tooltable;
        gcodefile = dlg->gcodefile;
    });
    dlg->open();
#else
    SettingsDialog dlg(this, home_dir);
    dlg.setValues(tooltable, gcodefile);

    if (dlg.exec() == QDialog::Accepted) {
        tooltable = dlg.tooltable;
        gcodefile = dlg.gcodefile;
    }
#endif

    return gcodefile.isEmpty() ? 1 : 0;
}

/// Saves the settings on the way out.
/// \param event the close event, passed on to QMainWindow
void MainWindow::closeEvent(QCloseEvent *event)
{
    saveSettings();
    QMainWindow::closeEvent(event);
}

// ---------------------------------------------------------------------------
// misc
// ---------------------------------------------------------------------------

/// Opens the project's issue tracker in the browser.
void MainWindow::helpIssues()
{
    QDesktopServices::openUrl(QUrl(u"https://github.com/QGCoder/qgcoder/issues"_s));
}

/// Opens the project's chat room in the browser.
void MainWindow::helpChat()
{
    QDesktopServices::openUrl(QUrl(u"https://gitter.im/QGCoder/qgcoder"_s));
}

/// Shows the busy indicator while an interpretation is running.
void MainWindow::showProgressBar()
{
    progressBar->show();
}

/// Hides the busy indicator once the run has finished.
void MainWindow::hideProgressBar()
{
    progressBar->hide();
}
