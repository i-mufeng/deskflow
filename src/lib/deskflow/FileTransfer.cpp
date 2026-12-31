// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#include "deskflow/FileTransfer.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "common/Settings.h"
#include "deskflow/FileStream.h"
#include "deskflow/ProtocolTypes.h"
#include "io/IStream.h"
#include "platform/FilePaste.h"

#include <QApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QLocale>
#include <QProgressDialog>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#if defined(Q_OS_WIN)
#include "platform/MSWindowsFileHelper.h"
#include <qt_windows.h>
#include <shlobj.h>
#include <wtsapi32.h>
#elif !defined(Q_OS_MACOS)
// Only the platforms with native file clipboard adapters advertise DFP1.
namespace FilePaste {
void arm(const QByteArray &, std::function<void()>) {}
void disarm() {}
bool current(const QByteArray &) { return false; }
bool sourceCurrent(const QStringList &) { return false; }
bool publish(const QByteArray &, const QStringList &) { return false; }
} // namespace FilePaste
#endif

namespace FileTransfer {
using namespace std::chrono_literals;
namespace {
constexpr int windowSize = 8; // at most 512 KiB in flight, including queued events
constexpr int requestSize = 16;
constexpr int offerSize = 36;
constexpr int maxFrame = FileSender::MaxFrame;
constexpr auto timeout = 90s;
constexpr auto offerLifetime = std::chrono::duration_cast<std::chrono::milliseconds>(30min).count();

struct Packet final : EventData
{
  std::shared_ptr<Link> peer;
  QByteArray bytes;
};

// Never do filesystem I/O with service privileges. Use the interactive
// user's profile for staging, including when deskflow-core runs as SYSTEM.
class UserFiles
{
public:
  UserFiles()
  {
#if defined(Q_OS_WIN)
    HANDLE process = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &process))
      return;
    TOKEN_ELEVATION elevation{};
    DWORD length = 0;
    const auto queried = GetTokenInformation(process, TokenElevation, &elevation, sizeof(elevation), &length);
    CloseHandle(process);
    if (!queried)
      return;
    if (elevation.TokenIsElevated) {
      DWORD session = 0;
      if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !WTSQueryUserToken(session, &m_user) ||
          !ImpersonateLoggedOnUser(m_user))
        return;
      m_impersonating = true;
    }
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, m_user, &local)))
      return;
    base = QDir::fromNativeSeparators(QString::fromWCharArray(local)) + QStringLiteral("/Temp");
    CoTaskMemFree(local);
#else
    base = QDir::tempPath();
#endif
  }

  ~UserFiles()
  {
#if defined(Q_OS_WIN)
    if (m_impersonating)
      RevertToSelf();
    if (m_user)
      CloseHandle(m_user);
#endif
  }
  QString base;
#if defined(Q_OS_WIN)
private:
  HANDLE m_user = nullptr;
  bool m_impersonating = false;
#endif
};

// Only purge old directories inside this application's private staging root.
// Leave recent files available for native asynchronous copies and re-paste.
QString stageTemplate(const QString &temp)
{
  QDir root(temp + QStringLiteral("/DeskflowFilePaste"));
  if (!root.mkpath(QStringLiteral(".")) || QFileInfo(root.path()).isSymLink())
    return {};
  const auto cutoff = QDateTime::currentDateTimeUtc().addDays(-1);
  const auto old = root.entryInfoList({QStringLiteral("paste-??????")}, QDir::Dirs | QDir::NoSymLinks);
  for (const auto &item : old) {
    if (item.lastModified() < cutoff && !item.isJunction() && !item.isSymLink())
      QDir(item.absoluteFilePath()).removeRecursively();
  }
  return root.filePath(QStringLiteral("paste-XXXXXX"));
}
} // namespace

class Job;
// A service offer contains only a key. The matching paths stay inside
// the interactive user's process and are never opened by the service.
struct Source
{
  QStringList paths;
  QByteArray userKey;
  bool isEmpty() const { return paths.isEmpty() && userKey.isEmpty(); }
  bool operator==(const Source &) const = default;
};

struct Link : std::enable_shared_from_this<Link>
{
  // Queue writes on Deskflow's event loop so packet headers and payloads can
  // never interleave with mouse/keyboard messages. Detach under the same lock.
  void post(char operation, const QByteArray &id, const QByteArray &body = {})
  {
    std::scoped_lock lock(mutex);
    if (!events || !ready)
      return;
    auto *packet = new Packet;
    packet->peer = shared_from_this();
    packet->bytes = QByteArray(kMsgFilePaste) + operation + id + body;
    events->addEvent(Event(EventTypes::FilePasteSending, this, packet));
  }

  std::mutex mutex;
  IEventQueue *events = nullptr;
  deskflow::IStream *stream = nullptr;
  bool server = false;
  bool enabled = false;
  std::atomic_bool ready{false};
  std::weak_ptr<Job> job;
  QByteArray token;
  Source source;
  bool filesCopied = false;
  QElapsedTimer offered;
  QByteArray pendingRequest; // protected by mutex until the job is attached
};

// Exactly one worker for a user-initiated transfer. Disk work, including
// enumeration and checksums, stays off both the UI and network event loops.
class Job final : public QThread
{
public:
  Job(std::shared_ptr<Link> peer, QByteArray request, Source files)
      : link(std::move(peer)), id(std::move(request)), source(std::move(files)) {}

  const std::shared_ptr<Link> link;
  const QByteArray id;
  const Source source; // empty when receiving
  std::atomic_bool cancelled{false};
  std::atomic<qint64> bytes{0}, total{0};
  QString error;
  bool success = false;

  void cancel()
  {
    {
      std::scoped_lock lock(m_mutex);
      cancelled = true;
    }
    m_changed.notify_one();
  }

  void input(char op, const QByteArray &payload)
  {
    {
      std::scoped_lock lock(m_mutex);
      if (cancelled)
        return;
      if (op == 'A' && !source.isEmpty() && m_pending > 0)
        --m_pending;
      else if (op == 'D' && source.isEmpty() && m_inbox.size() < windowSize)
        m_inbox.push_back(payload);
      else {
        m_peerCancelled = op == 'C';
        cancelled = true;
      }
    }
    m_changed.notify_one();
  }

  bool tryPublish(const QByteArray &token)
  {
    std::unique_lock lock(m_mutex);
    if (m_completed.isEmpty() || cancelled)
      return false;
    const bool ok = FilePaste::publish(token, m_completed);
    m_completed.clear();
    m_published = ok;
    if (!ok)
      cancelled = true;
    lock.unlock();
    m_changed.notify_one();
    return ok;
  }

protected:
  void run() override
  {
    if (source.isEmpty()) {
      UserFiles user;
      if (user.base.isEmpty())
        error = QStringLiteral("Cannot access the signed-in user's file area");
      else
        success = receiveFiles(user.base);
#ifdef Q_OS_WIN
    } else if (!source.userKey.isEmpty()) {
      MSWindowsFileReader sender(source.userKey, cancelled);
      success = sendFiles(sender);
    } else if (MSWindowsUserProcess::required()) {
      error = QStringLiteral("A user file helper is required for this selection");
#endif
    } else {
      FileSender sender(source.paths, [this] { return cancelled.load(); });
      success = sendFiles(sender);
    }
    if (!success && !m_peerCancelled)
      link->post('C', id);
  }

private:
  template <typename Predicate> bool waitFor(std::unique_lock<std::mutex> &lock, Predicate ready)
  {
    if (!m_changed.wait_for(lock, timeout, [&] { return cancelled || ready(); })) {
      error = QStringLiteral("File transfer timed out");
      return false;
    }
    return !cancelled;
  }

  template <typename Sender> bool sendFiles(Sender &sender)
  {
    while (!sender.done()) {
      std::unique_lock lock(m_mutex);
      if (!waitFor(lock, [&] { return m_pending < windowSize; }))
        return false;
      lock.unlock();
      QByteArray frame;
      if (!sender.next(frame)) {
        error = sender.error();
        return false;
      }
      if (cancelled)
        return false;
      bytes = sender.transferred();
      total = sender.total();
      lock.lock();
      ++m_pending;
      lock.unlock();
      link->post('D', id, frame);
    }
    std::unique_lock lock(m_mutex);
    return waitFor(lock, [&] { return !m_pending; });
  }

  bool receiveFiles(const QString &temp)
  {
    const auto pattern = stageTemplate(temp);
    if (pattern.isEmpty())
      return false;
    QTemporaryDir stage(pattern);
    if (!stage.isValid()) {
      error = stage.errorString();
      return false;
    }

    FileReceiver receiver(stage.path());
    while (!receiver.done()) {
      std::unique_lock lock(m_mutex);
      if (!waitFor(lock, [&] { return !m_inbox.empty(); }))
        return false;
      const auto frame = std::move(m_inbox.front());
      m_inbox.pop_front();
      lock.unlock();
      if (!receiver.consume(frame)) {
        error = receiver.error();
        return false;
      }
      bytes = receiver.transferred();
      total = receiver.total();
      if (receiver.done()) {
        lock.lock();
        m_completed = receiver.paths();
        if (!waitFor(lock, [&] { return m_published; }))
          return false;
        stage.setAutoRemove(false);
        lock.unlock();
      }
      link->post('A', id);
    }
    return true;
  }

  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::deque<QByteArray> m_inbox;
  int m_pending = 0;
  QStringList m_completed;
  bool m_published = false;
  std::atomic_bool m_peerCancelled{false};
};

namespace {
// This version addresses exactly one paired peer. A second capable client
// invalidates file offers instead of forwarding requests to the wrong host.
std::vector<std::shared_ptr<Link>> peers; // only accessed by the Deskflow event thread
std::shared_ptr<Link> activePeer()
{
  if (peers.size() == 1 && peers.front()->ready)
    return peers.front();
  return {};
}

void disconnectFiles(const std::shared_ptr<Link> &link)
{
  link->ready = false;
  link->filesCopied = false;
  link->token.clear();
  link->source = {};
  std::scoped_lock lock(link->mutex);
  link->pendingRequest.clear();
  if (auto job = link->job.lock())
    job->cancel();
}

class Controller final : public QObject
{
public:
  Controller()
  {
    connect(&m_poll, &QTimer::timeout, this, [this] { poll(); });
    m_poll.start(100);
  }

  ~Controller() override
  {
    clearOffer();
    if (m_job) {
      m_job->cancel();
      m_job->wait();
    }
  }

  void arm(const std::shared_ptr<Link> &link, const QByteArray &token)
  {
    if (!link->ready || (m_peer == link && m_token == token))
      return;
    clearOffer();
    m_peer = link;
    m_token = token;
    m_received.start();
    m_check.start();
    listen();
    LOG_INFO("file paste offer ready");
  }

  void request(const std::shared_ptr<Link> &link, const QByteArray &id, const Source &source)
  {
    // The user helper re-reads and validates its own clipboard at start.
    if (!link->ready || m_job || source.isEmpty() ||
        (source.userKey.isEmpty() && !FilePaste::sourceCurrent(source.paths))) {
      {
        std::scoped_lock lock(link->mutex);
        if (link->pendingRequest != id)
          return;
        link->pendingRequest.clear();
      }
      link->post('C', id);
      return;
    }
    begin(link, id, source);
  }

private:
  void clearOffer()
  {
    if (m_peer) {
      FilePaste::disarm();
      m_peer.reset();
      m_token.clear();
    }
  }

  void listen()
  {
    FilePaste::arm(m_token, [this, token = m_token] {
      if (m_job || !m_peer || !m_peer->ready || token != m_token || !FilePaste::current(token))
        return;
      const auto id = QUuid::createUuid().toRfc4122();
      begin(m_peer, id, {});
      m_peer->post('R', id, token);
    });
  }

  void begin(const std::shared_ptr<Link> &link, const QByteArray &id, const Source &source)
  {
    m_job = std::make_shared<Job>(link, id, source);
    {
      std::scoped_lock lock(link->mutex);
      if (!link->ready || (!source.isEmpty() && link->pendingRequest != id)) {
        m_job.reset();
        return;
      }
      if (!source.isEmpty())
        link->pendingRequest.clear();
      link->job = m_job;
    }
    m_receiving = source.isEmpty();
    m_attempt = m_receiving ? m_token : QByteArray{};
    const bool zh = QLocale::system().language() == QLocale::Chinese;
    m_caption = m_receiving ? (zh ? QStringLiteral("正在接收文件") : QStringLiteral("Receiving files"))
                            : (zh ? QStringLiteral("正在发送文件") : QStringLiteral("Sending files"));
    m_dialog = std::make_unique<QProgressDialog>(
        m_caption, zh ? QStringLiteral("取消") : QStringLiteral("Cancel"), 0, 0, nullptr,
        Qt::Tool | Qt::WindowStaysOnTopHint | Qt::WindowDoesNotAcceptFocus
    );
    m_dialog->setWindowTitle(QStringLiteral("Deskflow"));
    m_dialog->setAttribute(Qt::WA_ShowWithoutActivating);
    m_dialog->setAttribute(Qt::WA_QuitOnClose, false);
    m_dialog->setMinimumWidth(340);
    m_dialog->setMinimumDuration(500);
    m_dialog->setAutoClose(false);
    m_dialog->setAutoReset(false);
    connect(m_dialog.get(), &QProgressDialog::canceled, this, [this] {
      if (m_job)
        m_job->cancel();
    });
    m_dialog->setValue(0);
    LOG_INFO("file paste %s started", m_receiving ? "receive" : "send");
    m_job->start();
  }

  void poll()
  {
    if (m_peer && !m_peer->ready) {
      clearOffer();
    } else if (m_peer && !m_job && m_check.hasExpired(1000)) {
      m_check.restart();
      if (m_received.hasExpired(offerLifetime) || !FilePaste::current(m_token))
        clearOffer();
    }
    if (!m_job)
      return;
    if (m_receiving && !m_attempt.isEmpty()) {
      if (m_peer != m_job->link || m_token != m_attempt) {
        m_job->cancel();
      } else if (m_job->tryPublish(m_attempt)) {
        m_attempt.clear();
        clearOffer();
      }
    }
    const auto bytes = m_job->bytes.load();
    const auto total = m_job->total.load();
    if (total > 0 && !m_dialog->wasCanceled()) {
      m_dialog->setMaximum(1000);
      m_dialog->setValue(static_cast<int>(1000.0 * bytes / total));
      m_dialog->setLabelText(m_caption + QStringLiteral("  %1 / %2")
          .arg(QLocale().formattedDataSize(bytes), QLocale().formattedDataSize(total)));
    }
    if (!m_job->isFinished())
      return;
    m_job->wait();
    if (m_job->success) {
      LOG_INFO("file paste %s complete (%lld bytes)", m_receiving ? "receive" : "send", static_cast<long long>(bytes));
    } else if (!m_job->error.isEmpty()) {
      LOG_WARN("file paste failed: %s", qPrintable(m_job->error));
    } else {
      LOG_INFO("file paste cancelled");
    }
    m_job.reset();
    m_dialog.reset();
    if (m_peer)
      listen();
  }

  QTimer m_poll;
  QElapsedTimer m_received, m_check;
  std::shared_ptr<Link> m_peer;
  QByteArray m_token, m_attempt;
  std::shared_ptr<Job> m_job;
  std::unique_ptr<QProgressDialog> m_dialog;
  bool m_receiving = false;
  QString m_caption;
};

// Created before coreThread starts, destroyed after it joins.
std::unique_ptr<Controller> controller;
} // namespace

void start()
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
  QApplication::setQuitOnLastWindowClosed(false);
  controller = std::make_unique<Controller>();
#endif
}

void stop()
{
  controller.reset();
}

bool valid(const std::string &token)
{
  return token.size() == offerSize && token.compare(0, 4, "DFF1") == 0 &&
         token.find_first_not_of("0123456789abcdef", 4) == std::string::npos;
}

bool available()
{
  return activePeer() != nullptr;
}

void localChange(bool files)
{
  if (const auto link = activePeer()) {
    link->filesCopied = files;
    link->source = {};
    link->token.clear();
  }
}

bool localFiles()
{
  const auto link = activePeer();
  return link && link->filesCopied;
}

static std::string offerSource(const Source &source, qsizetype count)
{
  const auto link = activePeer();
  if (!link || source.isEmpty() || !count)
    return {};
  // Clipboard and selection map to the same native clipboard. Both reads
  // must give the receiver the same token.
  if (source != link->source || !link->offered.isValid() || link->offered.hasExpired(offerLifetime)) {
    link->source = source;
    link->token = "DFF1" + QUuid::createUuid().toRfc4122().toHex();
    link->offered.start();
    LOG_INFO("offering %lld clipboard item(s) for file paste", static_cast<long long>(count));
  }
  return link->token.toStdString();
}

std::string offer(const QStringList &paths)
{
  return offerSource({paths, {}}, paths.size());
}

#ifdef Q_OS_WIN
std::string offerUserFiles(const QByteArray &key, quint32 count)
{
  return offerSource({{}, key}, count);
}
#endif

void accept(const std::string &data)
{
  const auto link = activePeer();
  if (!link || !valid(data))
    return;
  localChange(false);
  const auto token = QByteArray::fromStdString(data);
  QMetaObject::invokeMethod(controller.get(), [link, token] { controller->arm(link, token); }, Qt::QueuedConnection);
}

Channel::Channel(IEventQueue *events, deskflow::IStream *stream, bool server) : m_link(std::make_shared<Link>())
{
  m_link->events = events;
  m_link->stream = stream;
  m_link->server = server;
  if (!controller)
    return;
  events->addHandler(EventTypes::FilePasteSending, m_link.get(), [this](const Event &e) {
    const auto &packet = static_cast<const Packet *>(e.getDataObject())->bytes;
    if (m_link->ready)
      m_link->stream->write(packet.constData(), static_cast<uint32_t>(packet.size()));
  });
}

Channel::~Channel()
{
  if (!controller)
    return;
  disconnectFiles(m_link);
  std::erase(peers, m_link);
  std::scoped_lock lock(m_link->mutex);
  m_link->events->removeHandler(EventTypes::FilePasteSending, m_link.get());
  m_link->events = nullptr;
}

bool Channel::configure(const OptionsList &options)
{
  if (!controller)
    return false;
  bool sharing = false, capacity = false, supported = m_link->server;
  for (size_t i = 0; i + 1 < options.size(); i += 2) {
    if (options[i] == kOptionClipboardSharing)
      sharing = options[i + 1] != 0;
    else if (options[i] == kOptionClipboardSharingSize)
      capacity = options[i + 1] != 0;
    else if (!m_link->server && options[i] == kOptionFilePaste)
      supported = options[i + 1] == 1;
  }

  disconnectFiles(m_link);
  std::erase(peers, m_link);
  m_link->enabled = supported && sharing && capacity &&
                    Settings::value(Settings::Security::TlsEnabled).toBool() &&
                    (!m_link->server || Settings::value(Settings::Security::CheckPeers).toBool());
  if (!m_link->enabled)
    return false;

  for (const auto &peer : peers)
    disconnectFiles(peer);
  peers.push_back(m_link);
  if (!m_link->server) {
    m_link->ready = true;
    m_link->post('H', {});
    LOG_INFO("negotiated encrypted file paste v1");
  }
  return true;
}

bool Channel::receive()
{
  // PacketStreamFilter only exposes complete packets. Read exactly the
  // remainder, never a length supplied by the sender inside the frame.
  const auto size = m_link->stream->getSize();
  if (!m_link->enabled || !size || size > 1 + requestSize + maxFrame)
    return false;
  QByteArray packet(size, Qt::Uninitialized);
  if (m_link->stream->read(packet.data(), size) != size)
    return false;
  if (m_link->server && packet == "H") {
    m_link->ready = peers.size() == 1;
    if (m_link->ready)
      LOG_INFO("negotiated encrypted file paste v1");
    return true;
  }
  if (activePeer() != m_link)
    return true;
  if (size < 1 + requestSize)
    return false;

  const auto op = packet.front();
  const auto id = packet.mid(1, requestSize);
  const auto body = packet.mid(1 + requestSize);
  if (op == 'R') {
    bool accepted = false;
    if (body.size() == offerSize && body == m_link->token && m_link->offered.isValid() &&
        !m_link->offered.hasExpired(offerLifetime)) {
      std::scoped_lock lock(m_link->mutex);
      if (m_link->pendingRequest.isEmpty()) {
        m_link->pendingRequest = id;
        accepted = true;
      }
    }
    if (!accepted) {
      m_link->post('C', id);
      return true;
    }
    QMetaObject::invokeMethod(controller.get(), [link = m_link, id, source = m_link->source] {
      controller->request(link, id, source);
    }, Qt::QueuedConnection);
    return true;
  }
  if ((op != 'A' && op != 'D' && op != 'C') || ((op == 'D') == body.isEmpty()))
    return false;
  std::shared_ptr<Job> job;
  {
    std::scoped_lock lock(m_link->mutex);
    // The peer can cancel before the GUI thread creates the sending job.
    if (op == 'C' && m_link->pendingRequest == id)
      m_link->pendingRequest.clear();
    job = m_link->job.lock();
  }
  if (job && job->id == id)
    job->input(op, body);
  return true;
}
} // namespace FileTransfer
