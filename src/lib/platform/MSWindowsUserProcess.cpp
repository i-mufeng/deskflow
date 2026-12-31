// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#include "platform/MSWindowsUserProcess.h"

#include "base/Log.h"

#include <QScopeGuard>
#include <qt_windows.h>
#include <UserEnv.h>
#include <Wtsapi32.h>

#include <algorithm>
#include <climits>
#include <string>

namespace {
struct Handle
{
  HANDLE value = nullptr;
  Handle() = default;
  Handle(const Handle &) = delete;
  Handle &operator=(const Handle &) = delete;
  ~Handle() { close(); }
  void close()
  {
    if (value && value != INVALID_HANDLE_VALUE)
      CloseHandle(value);
    value = nullptr;
  }
};

enum class Identity { User, Elevated, System, Invalid };

bool launchFailure(DWORD error = GetLastError())
{
  LOG_WARN("user file helper launch failed (Windows error %lu)", error);
  return false;
}

Identity identity(HANDLE token)
{
  DWORD size = 0;
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  TOKEN_ELEVATION_TYPE elevation{};
  if (!GetTokenInformation(token, TokenUser, user, sizeof(user), &size) ||
      !GetTokenInformation(token, TokenElevationType, &elevation, sizeof(elevation), &size))
    return Identity::Invalid;
  auto sid = reinterpret_cast<TOKEN_USER *>(user)->User.Sid;
  if (IsWellKnownSid(sid, WinLocalSystemSid))
    return Identity::System;
  if (IsWellKnownSid(sid, WinLocalServiceSid) || IsWellKnownSid(sid, WinNetworkServiceSid) ||
      IsWellKnownSid(sid, WinServiceSid) ||
      (*GetSidSubAuthorityCount(sid) && *GetSidSubAuthority(sid, 0) == SECURITY_SERVICE_ID_BASE_RID))
    return Identity::Invalid;
  // With UAC disabled, the signed-in user's default identity can report
  // TokenIsElevated but has no linked token. Only split tokens have a Full side.
  if (elevation == TokenElevationTypeFull)
    return Identity::Elevated;
  return (elevation == TokenElevationTypeDefault || elevation == TokenElevationTypeLimited)
             ? Identity::User : Identity::Invalid;
}

// Deskflow's service core is already in the user's interactive session.
// Never select a different session or obtain the token of another process.
bool sessionUser(Handle &user, bool &sameUser)
{
  DWORD session = 0, actual = 0, size = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) ||
      !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &user.value))
    return launchFailure();
  if (!session)
    return launchFailure(ERROR_ACCESS_DENIED);
  const auto caller = identity(user.value);
  sameUser = caller == Identity::User;
  if (caller == Identity::System) {
    user.close();
    if (!WTSQueryUserToken(session, &user.value))
      return launchFailure();
  }
  if (identity(user.value) == Identity::Elevated) {
    TOKEN_LINKED_TOKEN linked{};
    if (!GetTokenInformation(user.value, TokenLinkedToken, &linked, sizeof(linked), &size))
      return launchFailure();
    user.close();
    user.value = linked.LinkedToken;
  }
  TOKEN_TYPE type{};
  if (!GetTokenInformation(user.value, TokenType, &type, sizeof(type), &size) ||
      !GetTokenInformation(user.value, TokenSessionId, &actual, sizeof(actual), &size))
    return launchFailure();
  if (identity(user.value) != Identity::User || type != TokenPrimary || actual != session)
    return launchFailure(ERROR_ACCESS_DENIED);
  return true;
}
} // namespace

struct MSWindowsUserProcess::Process
{
  Handle input, output, job, child;
  PTP_TIMER timer = nullptr;
  std::atomic_bool expired{false};
  const std::atomic_bool *cancelled = nullptr;
  ULONGLONG deadlineMs = 0;

  ~Process()
  {
    if (timer)
      CloseThreadpoolTimer(timer);
    input.close(); // EOF allows a cooperative helper to release temporary files.
    output.close();
    if (child.value && WaitForSingleObject(child.value, 100) != WAIT_OBJECT_0) {
      job.close();
      WaitForSingleObject(child.value, 500);
    }
  }

  bool launch()
  {
    Handle user, childInput, childOutput, errors;
    bool sameUser = false;
    if (!sessionUser(user, sameUser))
      return false;
    std::wstring exe(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!length || length >= exe.size())
      return launchFailure();
    exe.resize(length);
    const auto slash = exe.rfind(L'\\');
    if (slash == std::wstring::npos || _wcsicmp(exe.c_str() + slash + 1, L"deskflow-core.exe"))
      return launchFailure(ERROR_INVALID_NAME);
    auto command = L"\"" + exe + L"\" --user-file-helper";
    const auto directory = exe.substr(0, slash + 1);

    // Non-inheritable by default. Only the child ends and a private stderr
    // sink may cross the process boundary, never the service's own handles.
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    errors.value = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (errors.value == INVALID_HANDLE_VALUE ||
        !CreatePipe(&childInput.value, &input.value, nullptr, 256 * 1024) ||
        !CreatePipe(&output.value, &childOutput.value, nullptr, 256 * 1024) ||
        !SetHandleInformation(childInput.value, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
        !SetHandleInformation(childOutput.value, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
      return launchFailure();

    // Assign at creation so even an abrupt service exit cannot orphan a
    // helper. Retain any inherited parent job limits and constrain only
    // this helper in its own nested job.
    job.value = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
      return launchFailure();

    STARTUPINFOEXW startup{};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
    if (!bytes)
      return launchFailure();
    auto storage = std::make_unique<unsigned char[]>(bytes);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 2, 0, &bytes))
      return launchFailure();
    const auto cleanup = qScopeGuard([&] { DeleteProcThreadAttributeList(startup.lpAttributeList); });
    HANDLE handles[]{childInput.value, childOutput.value, errors.value};
    if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   handles, sizeof(handles), nullptr, nullptr) ||
        !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                   &job.value, sizeof(job.value), nullptr, nullptr))
      return launchFailure();

    wchar_t desktop[] = L"winsta0\\default";
    auto &si = startup.StartupInfo;
    si.cb = sizeof(startup);
    si.lpDesktop = desktop;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = childInput.value;
    si.hStdOutput = childOutput.value;
    si.hStdError = errors.value;
    LPVOID environment = nullptr;
    if (!CreateEnvironmentBlock(&environment, user.value, FALSE))
      return launchFailure();
    const auto release = qScopeGuard([environment] { DestroyEnvironmentBlock(environment); });
    timer = CreateThreadpoolTimer(onTimeout, this, nullptr);
    if (!timer)
      return launchFailure();
    PROCESS_INFORMATION info{};
    constexpr DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW;
    const BOOL started = sameUser
        ? CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, flags, environment,
                         directory.c_str(), &si, &info)
        : CreateProcessAsUserW(user.value, exe.c_str(), command.data(), nullptr, nullptr, TRUE, flags, environment,
                               directory.c_str(), &si, &info);
    if (!started)
      return launchFailure();
    child.value = info.hProcess;
    CloseHandle(info.hThread);
    return true;
  }

  // Anonymous pipes are synchronous. Enforce a single deadline for the
  // whole operation, including partial reads and backpressure on writes.
  static void CALLBACK onTimeout(PTP_CALLBACK_INSTANCE, void *context, PTP_TIMER)
  {
    auto &self = *static_cast<Process *>(context);
    if (self.cancelled && !self.cancelled->load() && GetTickCount64() < self.deadlineMs)
      return;
    self.expired = true;
    TerminateJobObject(self.job.value, ERROR_TIMEOUT);
  }

  bool transfer(char *out, const char *in, int size, int timeoutMs, const std::atomic_bool *cancel = nullptr)
  {
    if (size == 0)
      return true;
    if (size < 0 || (!out && !in) || timeoutMs <= 0 || (cancel && cancel->load()))
      return false;
    // Only poll cancellation during a blocked call. Normal transfers never
    // sleep or wait for the next timer tick.
    cancelled = cancel;
    deadlineMs = GetTickCount64() + timeoutMs;
    const int interval = cancel ? (std::min)(25, timeoutMs) : timeoutMs;
    LARGE_INTEGER due{};
    due.QuadPart = -10000LL * interval;
    FILETIME deadline{due.LowPart, static_cast<DWORD>(due.HighPart)};
    SetThreadpoolTimer(timer, &deadline, cancel ? interval : 0, 0);
    int position = 0;
    while (position < size && !expired) {
      const auto remaining = static_cast<DWORD>(size - position);
      DWORD n = 0;
      const BOOL ok = in ? WriteFile(input.value, in + position, remaining, &n, nullptr)
                         : ReadFile(output.value, out + position, remaining, &n, nullptr);
      if (!ok || !n || n > remaining)
        break;
      position += static_cast<int>(n);
    }
    SetThreadpoolTimer(timer, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer, TRUE);
    cancelled = nullptr;
    return !expired && position == size && (!cancel || !cancel->load());
  }
};

MSWindowsUserProcess::MSWindowsUserProcess() = default;
MSWindowsUserProcess::~MSWindowsUserProcess() = default;

bool MSWindowsUserProcess::required()
{
  Handle token;
  return !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value) || identity(token.value) != Identity::User;
}

bool MSWindowsUserProcess::start()
{
  stop();
  auto process = std::make_unique<Process>();
  if (!process->launch())
    return false;
  m_process = std::move(process);
  return true;
}

bool MSWindowsUserProcess::running() const
{
  return m_process && WaitForSingleObject(m_process->child.value, 0) == WAIT_TIMEOUT;
}

bool MSWindowsUserProcess::write(const QByteArray &bytes, int timeoutMs)
{
  if (m_process && bytes.size() <= INT_MAX &&
      m_process->transfer(nullptr, bytes.constData(), static_cast<int>(bytes.size()), timeoutMs))
    return true;
  stop();
  return false;
}

bool MSWindowsUserProcess::read(char *out, int size, int timeoutMs, const std::atomic_bool *cancelled)
{
  if (m_process && m_process->transfer(out, nullptr, size, timeoutMs, cancelled))
    return true;
  stop();
  return false;
}

void MSWindowsUserProcess::stop()
{
  m_process.reset();
}
