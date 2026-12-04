#include "objects.h"
#include "CustomChannelsClient.h"
#include "AlbumArtFiles.h"
#include "ExternalServiceName.h"
#include <Common.h>

#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstdlib>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <glob.h>
#include <string>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

using std::string;

string getenvOrDefault(const char *name, const string &fallback)
{
  const char *value = std::getenv(name);
  if (value == nullptr || value[0] == '\0') {
    return fallback;
  }
  return value;
}

string jsonStringOrEmpty(const json &j, const char *key)
{
  if (!j.is_object() || !j.contains(key) || !j[key].is_string()) {
    return "";
  }
  return j[key].get<string>();
}

bool jsonStatusSuccess(const json &j)
{
  return j.is_object() && j.contains("status") && j["status"].is_string() && j["status"].get<string>() == "success";
}
namespace {
  using Clock = std::chrono::steady_clock;
  using Seconds = std::chrono::seconds;
  using Minutes = std::chrono::minutes;

  constexpr auto autoRefreshInterval = Minutes(20);
  constexpr auto accessRefreshLeadTime = Minutes(5);    // refresh this long before accessExpiresAt
  constexpr auto expiringRefreshRetryDelay = Seconds(30);
  constexpr auto autoChannelsFetchInterval = Minutes(15);
  constexpr auto channelsRetryDelay = Seconds(30);
  constexpr auto accessRejectAfterRefreshGrace = Seconds(60);
  constexpr auto autoNextRetryDelay = Seconds(1);
  constexpr auto websiteReachabilityProbeInterval = Seconds(2);
  constexpr uint32_t maxAutoNextFailures = 5;

  // The server reports errors as HTTP 200 with {"status":"failed","message":...}, e.g.
  // "Expired refresh_token. User must reauthorize", "Unauthorized refresh_token", "Expired access token".
  bool serverRejected(const CustomChannelsClient::Response &r)
  {
    if (!r.transportOk)
      return false;
    if (r.httpStatus == 401 || r.httpStatus == 403)
      return true;
    return r.httpStatus >= 200 && r.httpStatus < 300 && jsonStringOrEmpty(r.body, "status") == "failed";
  }

  bool accessTokenRejected(const CustomChannelsClient::Response &r)
  {
    if (!serverRejected(r))
      return false;
    if (r.httpStatus == 401 || r.httpStatus == 403)
      return true;
    string message = jsonStringOrEmpty(r.body, "message");
    std::transform(message.begin(), message.end(), message.begin(), [](unsigned char c) { return std::tolower(c); });
    return message.find("access token") != string::npos || message.find("access_token") != string::npos;
  }

  // Parses the server's UTC timestamps, e.g. "2026-11-07T22:10:02.550679Z"
  bool parseUtcTimestamp(const string &text, std::chrono::system_clock::time_point &out)
  {
    std::tm tm{};
    if (std::sscanf(text.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d",
                    &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6)
      return false;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    const time_t t = timegm(&tm);
    if (t == static_cast<time_t>(-1))
      return false;
    out = std::chrono::system_clock::from_time_t(t);
    return true;
  }

  std::string chooseIdentifier()
  {
    char hostname[256] = {0};
    if (gethostname(hostname, sizeof(hostname) - 1) == 0 && hostname[0] != '\0')
    {
      return std::string(hostname);
    }
    return "trevally-player";
  }
  // The identifier stays the hostname: a new one would register the panel as another listener.
  std::string chooseDisplayName()
  {
    return externalServiceName();
  }
}

class UrlPlaybackProcess {
public:
  bool start(const string &url)
  {
    stop();

    // -rw_timeout: a stalled stream ends ffmpeg after 15 s (and with it the player, so automation moves on), instead of
    // leaving it waiting for data forever
    const string baseCmd = getenvOrDefault(
      "CUSTOMCHANNELS_PLAYER_CMD",
      "ffmpeg -nostdin -loglevel warning -rw_timeout 15000000 -i \"%URL%\" -f wav - 2>/tmp/customchannels-ffmpeg.log | aplay -D net_audio 2>/tmp/customchannels-aplay.log");

    string cmd = baseCmd;
    const size_t tokenPos = cmd.find("%URL%");
    if (tokenPos != string::npos) {
      cmd.replace(tokenPos, 5, url);
    } else {
      cmd += " \"" + url + "\"";
    }

    const pid_t child = fork();
    if (child == 0) {
      setpgid(0, 0);
      execl("/bin/sh", "sh", "-c", cmd.c_str(), (char *)nullptr);
      _exit(127);
    }

    if (child < 0) {
      return false;
    }

    // Ensure the launched command runs in its own process group so stop()
    // can terminate shell pipelines and descendants reliably.
    setpgid(child, child);
    pid = child;
    return true;
  }

  // Ends the player: SIGTERM to its process group, then SIGKILL to whatever is left after 1.5 s. Done only when the whole
  // group is gone, not just the shell: a player blocked on a stalled stream ignores SIGTERM (ffmpeg waiting on the
  // network, aplay waiting on ffmpeg) while the shell exits, and it would keep net_audio, which takes one client at a
  // time, so every following track failed with "Device or resource busy".
  bool stop()
  {
    if (pid <= 0) {
      return true;
    }
    const pid_t group = pid;
    if (!groupAlive(group)) {
      pid = -1;
      return true;
    }

    signalPlayback(SIGTERM);
    if (!waitForGroup(group, 30)) {
      signalPlayback(SIGKILL);
      if (!waitForGroup(group, 20)) {
        return false;
      }
    }
    pid = -1;
    return true;
  }

  bool isRunning()
  {
    if (pid <= 0) {
      return false;
    }

    int status = 0;
    const pid_t rc = waitpid(pid, &status, WNOHANG);
    if (rc == 0 || (rc < 0 && errno != ECHILD)) {
      return true;
    }

    // The shell ended, so the pipeline has, unless part of it hangs (see stop()): end that too
    const pid_t group = pid;
    if (groupAlive(group)) {
      (void)kill(-group, SIGKILL);
      (void)waitForGroup(group, 10);
    }
    pid = -1;
    return false;
  }

  // The player outputs audio: an ALSA playback stream of one of its processes is running. Where the kernel has no
  // /proc/asound (e.g. a host build), whether the player runs.
  bool audioRunning()
  {
    if (!isRunning()) {
      return false;
    }
    glob_t found{};
    if (glob("/proc/asound/card*/pcm*p/sub*/status", 0, nullptr, &found) != 0) {
      globfree(&found);
      return access("/proc/asound", F_OK) != 0;
    }
    bool running = false;
    for (size_t i = 0; i < found.gl_pathc && !running; ++i) {
      std::ifstream status(found.gl_pathv[i]);
      string line;
      bool stateRunning = false;
      pid_t owner = -1;
      while (std::getline(status, line)) {
        if (line.rfind("state:", 0) == 0) {
          stateRunning = line.find("RUNNING") != string::npos;
        } else if (line.rfind("owner_pid", 0) == 0) {
          const size_t colon = line.find(':');
          if (colon != string::npos) {
            owner = static_cast<pid_t>(std::atoi(line.c_str() + colon + 1));
          }
        }
      }
      running = stateRunning && owner > 0 && processGroup(owner) == pid;
    }
    globfree(&found);
    return running;
  }

private:
  // Any process of the player's group still exists. Reaps the shell once it has exited (the other members are reparented
  // to init when the shell is gone, which reaps them).
  static bool groupAlive(pid_t group)
  {
    int status = 0;
    (void)waitpid(group, &status, WNOHANG);
    return kill(-group, 0) == 0 || errno != ESRCH;
  }

  // Polls every 50 ms, up to polls times, until the group is gone; true when it is
  static bool waitForGroup(pid_t group, int polls)
  {
    for (int i = 0; i < polls; ++i) {
      if (!groupAlive(group)) {
        return true;
      }
      usleep(50 * 1000);
    }
    return !groupAlive(group);
  }

  // process group of a process, -1 when unknown. /proc/<pid>/stat: "pid (comm) state ppid pgrp ..."; comm may hold spaces
  static pid_t processGroup(pid_t p)
  {
    std::ifstream stat("/proc/" + std::to_string(p) + "/stat");
    string text;
    std::getline(stat, text);
    const size_t end = text.rfind(')');
    if (end == string::npos) {
      return -1;
    }
    char state = 0;
    int ppid = 0, pgrp = -1;
    if (std::sscanf(text.c_str() + end + 1, " %c %d %d", &state, &ppid, &pgrp) != 3) {
      return -1;
    }
    return static_cast<pid_t>(pgrp);
  }

  void signalPlayback(int signo)
  {
    if (pid <= 0) {
      return;
    }

    // Signal process group first, then direct child as fallback.
    if (kill(-pid, signo) != 0 && errno != ESRCH) {
      (void)kill(pid, signo);
      return;
    }

    (void)kill(pid, signo);
  }

  pid_t pid = -1;
};

CustomChannels::CustomChannels(string path, Object *parent)
  : LeafObject(path, parent)
{
  string name;

  name = "enable"; elements[name] = enabledPtr = std::make_shared<BoolControl>(path + "/" + name, this, false);
  // status: not_configured (no account), awaiting_user_authorization, authenticated, auth_required (sign in again),
  // firmware_error (the firmware lacks the developer key)
  name = "status"; elements[name] = statusPtr = std::make_shared<StringSensor>(path + "/" + name, this, "not_configured", 64);
  // Persisted: the sign-in was rejected (e.g. expired) and the user must sign in again, so that status is still
  // auth_required rather than ready after a restart, when the tokens are gone. Cleared by signing in or unpair.
  name = "reauthRequired"; elements[name] = reauthRequiredPtr = std::make_shared<BoolControl>(path + "/" + name, this, false);
  name = "lastError"; elements[name] = lastErrorPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 1024);
  name = "websiteReachable"; elements[name] = websiteReachablePtr = std::make_shared<BoolSensor>(path + "/" + name, this, false);

  name = "registerListener"; elements[name] = registerListenerPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);
  name = "authUrl"; elements[name] = authUrlPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 1024);
  name = "authCode"; elements[name] = authCodePtr = std::make_shared<StringControl>(path + "/" + name, this, "", 256, false, true);
  name = "exchangeAuthCode"; elements[name] = exchangeAuthCodePtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);
  name = "redirectUrl"; elements[name] = redirectUrlPtr = std::make_shared<StringControl>(path + "/" + name, this, "https://localhost/customchannels/callback", 512, true, true);
  name = "successUrl"; elements[name] = successUrlPtr = std::make_shared<StringControl>(path + "/" + name, this, "", 512, true, true);
  name = "accessToken"; elements[name] = accessTokenPtr = std::make_shared<StringControl>(path + "/" + name, this, "", 2048, true, false);
  name = "refreshToken"; elements[name] = refreshTokenValuePtr = std::make_shared<StringControl>(path + "/" + name, this, "", 2048, true, false);
  name = "accessExpiresAt"; elements[name] = accessExpiresAtPtr = std::make_shared<StringControl>(path + "/" + name, this, "", 128, true, false);
  name = "refreshExpiresAt"; elements[name] = refreshExpiresAtPtr = std::make_shared<StringControl>(path + "/" + name, this, "", 128, true, false);
  name = "refreshAccess"; elements[name] = refreshTokenPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);
  // Forgets the account (tokens, channels) and stops playback; works while disabled too
  name = "unpair"; elements[name] = unpairPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);
 
  name = "zone"; elements[name] = zonePtr = std::make_shared<StringControl>(path + "/" + name, this, "", 128, true, true);
  name = "format"; elements[name] = formatPtr = std::make_shared<StringControl>(path + "/" + name, this, "", 16, true, true);
  name = "fetchChannels"; elements[name] = fetchChannelsPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);
  name = "channels"; elements[name] = channelsPtr = std::make_shared<JsonSensor>(path + "/" + name, this, json::array());
  name = "channelId"; elements[name] = channelIdPtr = std::make_shared<UInt32Control>(path + "/" + name, this, 0, 99999999, 0, "id", true, true);

  name = "nowPlaying"; elements[name] = nowPlayingPtr = std::make_shared<JsonSensor>(path + "/" + name, this, json::object());
  // Common track schema, same as bluetooth and soundtrack: filled from nowPlaying.metadata, empty when disabled or unknown.
  // trackAlbumArt is the path of the downloaded album art file (the albumart_large image, else albumart_small); the file
  // name changes with every new image; empty until the download has finished.
  name = "trackTitle"; elements[name] = trackTitlePtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 128);
  name = "trackArtist"; elements[name] = trackArtistPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 128);
  name = "trackAlbum"; elements[name] = trackAlbumPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 128);
  // Length of the track and the position in it: Custom Channels does not provide them, so both stay 0
  name = "trackDuration"; elements[name] = std::make_shared<UInt32Sensor>(path + "/" + name, this, 0, __UINT32_MAX__, 0, "s");
  name = "trackPosition"; elements[name] = std::make_shared<UInt32Sensor>(path + "/" + name, this, 0, __UINT32_MAX__, 0, "s");
  name = "trackAlbumArt"; elements[name] = trackAlbumArtPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 64);
  // URL the trackAlbumArt image was fetched from (albumart_large, or albumart_small when that is what was downloaded); empty whenever trackAlbumArt is
  name = "trackAlbumArtUrl"; elements[name] = trackAlbumArtUrlPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 1024);
  name = "isPlaying"; elements[name] = isPlayingPtr = std::make_shared<BoolSensor>(path + "/" + name, this, false);
  // playbackState: "playing" while the stream's audio is output, "loading" from play or next until it is (also between
  // tracks), for at most 15 s (then lastError is set), "stopped" otherwise, also while the provider is unreachable
  // (websiteReachable=false; playback resumes by itself) or no channelId is set. Custom Channels has no pause.
  name = "playbackState"; elements[name] = playbackStatePtr = std::make_shared<StringSensor>(path + "/" + name, this, "stopped", 16);
  // libraryState: "loaded" once channels has been fetched (it may be empty), "loading" before that, "error" when fetching
  // failed (retried automatically), "unavailable" while not enabled or not signed in.
  name = "libraryState"; elements[name] = libraryStatePtr = std::make_shared<StringSensor>(path + "/" + name, this, "unavailable", 16);
  name = "play"; elements[name] = playPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, true, true);
  name = "next"; elements[name] = nextPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);
  name = "volume"; elements[name] = volumePtr = std::make_shared<UInt32Control>(path + "/" + name, this, 0, 100, 100, "percent", true, true);
  name = "mute"; elements[name] = mutePtr = std::make_shared<BoolControl>(path + "/" + name, this, false, true, true);
}

CustomChannels::~CustomChannels()
{
  stopWorker();
  if (playback != nullptr) {
    playback->stop();
  }
}

void CustomChannels::initialize()
{
  LeafObject::initialize();
  loadConfiguration();
  playback = std::make_unique<UrlPlaybackProcess>();
  startWorker();
  wasEnabled = enabledPtr->get();
}

void CustomChannels::loadConfiguration()
{
  apiUrl = getenvOrDefault("CUSTOMCHANNELS_API_URL", "https://pro.customchannels.net");
  #if true //  use WAP developer key by default for testing
  developerKey = getenvOrDefault("CUSTOMCHANNELS_DEVELOPER_KEY", "4be65ee10394693ef79672a525fb5e48");
  #else
  developerKey = getenvOrDefault("CUSTOMCHANNELS_DEVELOPER_KEY", "");
  #endif

  client = std::make_unique<CustomChannelsClient>(apiUrl, developerKey);
  if (!client->isConfigured()) {
    statusPtr->set("firmware_error");
    setError("Custom Channels is missing its developer key in the firmware. Set CUSTOMCHANNELS_DEVELOPER_KEY and optionally CUSTOMCHANNELS_API_URL");
    return;
  }

  if (isAuthenticated()) {
    // Expired while the device was off: not authenticated, though the server only confirms it (and the tokens are
    // only dropped) when enabled; the bootstrap refresh still runs then.
    statusPtr->set(refreshTokenExpired() ? "auth_required" : "authenticated");
    pendingBootstrapRefresh = true;
  } else {
    statusPtr->set(reauthRequiredPtr->get() ? "auth_required" : "not_configured");
  }
  lastErrorPtr->set("");
}

size_t CustomChannels::requestKindIndex(WorkerRequestKind kind)
{
  return static_cast<size_t>(kind);
}

void CustomChannels::startWorker()
{
  std::lock_guard<std::mutex> lock(workerMutex);
  if (workerThread.joinable()) {
    return;
  }

  workerStopRequested = false;
  workerThread = std::thread(&CustomChannels::workerLoop, this);
}

void CustomChannels::stopWorker()
{
  {
    std::lock_guard<std::mutex> lock(workerMutex);
    workerStopRequested = true;
  }
  workerCv.notify_all();

  if (workerThread.joinable()) {
    workerThread.join();
  }

  std::lock_guard<std::mutex> lock(workerMutex);
  requestQueue.clear();
  responseQueue.clear();
  queuedCounts.fill(0);
  inflightCounts.fill(0);
}

bool CustomChannels::enqueueWorkerRequest(const WorkerRequest &request)
{
  std::lock_guard<std::mutex> lock(workerMutex);
  if (workerStopRequested) {
    return false;
  }

  requestQueue.push_back(request);
  ++queuedCounts[requestKindIndex(request.kind)];
  workerCv.notify_one();
  return true;
}

bool CustomChannels::hasPendingOrInFlight(WorkerRequestKind kind) const
{
  std::lock_guard<std::mutex> lock(workerMutex);
  const size_t idx = requestKindIndex(kind);
  return queuedCounts[idx] > 0 || inflightCounts[idx] > 0;
}

void CustomChannels::cancelPendingWork()
{
  std::lock_guard<std::mutex> lock(workerMutex);
  ++workerEpoch;
  requestQueue.clear();
  responseQueue.clear();
  queuedCounts.fill(0);
}

void CustomChannels::workerLoop()
{
  while (true)
  {
    WorkerRequest request;
    {
      std::unique_lock<std::mutex> lock(workerMutex);
      workerCv.wait(lock, [&]() { return workerStopRequested || !requestQueue.empty(); });
      if (workerStopRequested && requestQueue.empty()) {
        return;
      }

      request = requestQueue.front();
      requestQueue.pop_front();

      const size_t idx = requestKindIndex(request.kind);
      if (queuedCounts[idx] > 0) {
        --queuedCounts[idx];
      }
      ++inflightCounts[idx];
    }

    WorkerResponse response;
    response.kind = request.kind;
    response.epoch = request.epoch;
    response.fromAutomation = request.fromAutomation;
    response.forceNext = request.forceNext;
    response.channelId = request.channelId;
    response.accessToken = request.accessToken;

    if (client == nullptr || !client->isConfigured()) {
      response.localError = "Custom Channels client unavailable";
    } else {
      switch (request.kind)
      {
        case WorkerRequestKind::RegisterListener:
          response.apiResponse = client->registerListener(
            chooseIdentifier(), request.redirectUrl, request.successUrl, chooseDisplayName());
          break;

        case WorkerRequestKind::ExchangeAuthCode:
          response.apiResponse = client->requestAccessToken(request.authCode);
          break;

        case WorkerRequestKind::RefreshToken:
          response.apiResponse = client->refreshAccessToken(request.refreshToken);
          break;

        case WorkerRequestKind::FetchChannels:
          response.apiResponse = client->getChannels(request.accessToken);
          break;

        case WorkerRequestKind::PlayNow:
          response.apiResponse = client->getNowPlaying(
            request.accessToken,
            request.channelId,
            request.format,
            request.zone);
          break;

        case WorkerRequestKind::Count:
          response.localError = "Invalid worker request kind";
          break;
      }
    }

    {
      std::lock_guard<std::mutex> lock(workerMutex);
      responseQueue.push_back(std::move(response));
    }
  }
}

bool CustomChannels::enqueueRegisterListener(bool fromAutomation)
{
  WorkerRequest request;
  request.kind = WorkerRequestKind::RegisterListener;
  request.fromAutomation = fromAutomation;
  request.forceNext = false;
  request.redirectUrl = redirectUrlPtr->get();
  request.successUrl = successUrlPtr->get();
  {
    std::lock_guard<std::mutex> lock(workerMutex);
    request.epoch = workerEpoch;
  }

  if (!enqueueWorkerRequest(request)) {
    setError("Custom Channels worker unavailable");
    registerListenerPtr->set(false);
    return false;
  }

  return true;
}

bool CustomChannels::enqueueExchangeAuthCode(bool fromAutomation)
{
  const string code = authCodePtr->get();
  if (code.empty()) {
    setError("authCode is empty");
    exchangeAuthCodePtr->set(false);
    return false;
  }

  WorkerRequest request;
  request.kind = WorkerRequestKind::ExchangeAuthCode;
  request.fromAutomation = fromAutomation;
  request.authCode = code;
  {
    std::lock_guard<std::mutex> lock(workerMutex);
    request.epoch = workerEpoch;
  }

  if (!enqueueWorkerRequest(request)) {
    setError("Custom Channels worker unavailable");
    exchangeAuthCodePtr->set(false);
    return false;
  }

  return true;
}

bool CustomChannels::enqueueRefreshToken(bool fromAutomation)
{
  const string refreshToken = refreshTokenValuePtr->get();
  if (refreshToken.empty()) {
    setError("No refresh token available");
    if (!fromAutomation) {
      refreshTokenPtr->set(false);
    }
    return false;
  }

  WorkerRequest request;
  request.kind = WorkerRequestKind::RefreshToken;
  request.fromAutomation = fromAutomation;
  request.refreshToken = refreshToken;
  {
    std::lock_guard<std::mutex> lock(workerMutex);
    request.epoch = workerEpoch;
  }

  if (!enqueueWorkerRequest(request)) {
    setError("Custom Channels worker unavailable");
    if (!fromAutomation) {
      refreshTokenPtr->set(false);
    }
    return false;
  }

  lastRefreshAttemptAt = Clock::now();
  return true;
}

bool CustomChannels::enqueueFetchChannels(bool fromAutomation)
{
  const string accessToken = accessTokenPtr->get();
  if (accessToken.empty()) {
    setError("Access token not available");
    if (!fromAutomation) {
      fetchChannelsPtr->set(false);
    }
    return false;
  }

  WorkerRequest request;
  request.kind = WorkerRequestKind::FetchChannels;
  request.fromAutomation = fromAutomation;
  request.accessToken = accessToken;
  {
    std::lock_guard<std::mutex> lock(workerMutex);
    request.epoch = workerEpoch;
  }

  if (!enqueueWorkerRequest(request)) {
    setError("Custom Channels worker unavailable");
    if (!fromAutomation) {
      fetchChannelsPtr->set(false);
    }
    return false;
  }

  return true;
}

bool CustomChannels::enqueuePlayNow(bool forceNext, bool fromAutomation)
{
  const string accessToken = accessTokenPtr->get();
  if (accessToken.empty()) {
    if (!refreshTokenValuePtr->get().empty()) {
      pendingBootstrapRefresh = true;
      setError("Access token not available; attempting token refresh");
    } else {
      setError("Access token not available");
    }
    if (forceNext) {
      nextPtr->set(false);
    }
    return false;
  }

  const uint32_t channelId = channelIdPtr->get();
  if (channelId == 0) {
    setError("channelId must be set before play");
    if (forceNext) {
      nextPtr->set(false);
    }
    return false;
  }

  WorkerRequest request;
  request.kind = WorkerRequestKind::PlayNow;
  request.fromAutomation = fromAutomation;
  request.forceNext = forceNext;
  request.accessToken = accessToken;
  request.channelId = channelId;
  request.format = formatPtr->get();
  request.zone = zonePtr->get();
  {
    std::lock_guard<std::mutex> lock(workerMutex);
    request.epoch = workerEpoch;
  }

  if (!enqueueWorkerRequest(request)) {
    setError("Custom Channels worker unavailable");
    if (forceNext) {
      nextPtr->set(false);
    }
    return false;
  }

  return true;
}

void CustomChannels::applyRegisterListenerResponse(const WorkerResponse &response)
{
  registerListenerPtr->set(false);

  if (!response.localError.empty()) {
    setError(response.localError);
    statusPtr->set("auth_required");
    return;
  }

  if (!response.apiResponse.transportOk || !jsonStatusSuccess(response.apiResponse.body)) {
    const string apiMessage = jsonStringOrEmpty(response.apiResponse.body, "message");
    setError(apiMessage.empty() ?
      (response.apiResponse.error.empty() ? "register listener failed" : response.apiResponse.error) :
      apiMessage);
    statusPtr->set("auth_required");
    return;
  }

  authUrlPtr->set(jsonStringOrEmpty(response.apiResponse.body, "auth_url"));
  const string authCode = jsonStringOrEmpty(response.apiResponse.body, "auth_code");
  if (!authCode.empty()) {
    authCodePtr->set(authCode);
  }
  statusPtr->set("awaiting_user_authorization");
  setError("");
}

void CustomChannels::applyExchangeAuthCodeResponse(const WorkerResponse &response)
{
  exchangeAuthCodePtr->set(false);

  if (!response.localError.empty()) {
    setError(response.localError);
    statusPtr->set("auth_required");
    return;
  }

  if (!response.apiResponse.transportOk || !jsonStatusSuccess(response.apiResponse.body)) {
    const string apiMessage = jsonStringOrEmpty(response.apiResponse.body, "message");
    setError(apiMessage.empty() ?
      (response.apiResponse.error.empty() ? "access token exchange failed" : response.apiResponse.error) :
      apiMessage);
    statusPtr->set("auth_required");
    return;
  }

  const string accessToken = jsonStringOrEmpty(response.apiResponse.body, "access_token");
  const string refreshToken = jsonStringOrEmpty(response.apiResponse.body, "refresh_token");
  const string accessExpiresAt = jsonStringOrEmpty(response.apiResponse.body, "access_expires_at");
  const string refreshExpiresAt = jsonStringOrEmpty(response.apiResponse.body, "refresh_expires_at");

  if (accessToken.empty()) {
    setError("missing access token in response");
    statusPtr->set("auth_required");
    return;
  }

  accessTokenPtr->set(accessToken);
  refreshTokenValuePtr->set(refreshToken);
  accessExpiresAtPtr->set(accessExpiresAt);
  refreshExpiresAtPtr->set(refreshExpiresAt);

  statusPtr->set("authenticated");
  reauthRequiredPtr->set(false);
  channelsRetryAt = {};
  lastRefreshAttemptAt = Clock::now(); // fresh tokens: no refresh needed (it would revoke the access token)
  lastRefreshSuccessAt = Clock::now();
  setError("");
}

void CustomChannels::applyRefreshTokenResponse(const WorkerResponse &response)
{
  refreshTokenPtr->set(false);

  if (!response.localError.empty()) {
    setError(response.localError);
    pendingFetchAfterRefresh = false;
    return;
  }

  if (!response.apiResponse.transportOk || !jsonStatusSuccess(response.apiResponse.body)) {
    const string apiMessage = jsonStringOrEmpty(response.apiResponse.body, "message");
    setError(apiMessage.empty() ?
      (response.apiResponse.error.empty() ? "token refresh failed" : response.apiResponse.error) :
      apiMessage);

    // Keep existing tokens for transient transport/service failures; a rejection by the server means the refresh token
    // is no good any more (expired or revoked) and the user must sign in again.
    if (serverRejected(response.apiResponse)) {
      requireReauth(lastErrorPtr->get());
    } else {
      pendingBootstrapRefresh = !refreshTokenValuePtr->get().empty();
    }
    pendingFetchAfterRefresh = false;
    return;
  }

  const string refreshedAccessToken = jsonStringOrEmpty(response.apiResponse.body, "access_token");
  const string refreshedRefreshToken = jsonStringOrEmpty(response.apiResponse.body, "refresh_token");
  if (refreshedAccessToken.empty() || refreshedRefreshToken.empty()) {
    setError("token refresh response missing token fields");
    pendingBootstrapRefresh = !refreshTokenValuePtr->get().empty();
    pendingFetchAfterRefresh = false;
    return;
  }

  accessTokenPtr->set(refreshedAccessToken);
  refreshTokenValuePtr->set(refreshedRefreshToken);
  accessExpiresAtPtr->set(jsonStringOrEmpty(response.apiResponse.body, "access_expires_at"));
  refreshExpiresAtPtr->set(jsonStringOrEmpty(response.apiResponse.body, "refresh_expires_at"));

  statusPtr->set("authenticated");
  pendingFetchAfterRefresh = true;
  channelsRetryAt = {};
  lastRefreshSuccessAt = Clock::now();
  setError("");
}

void CustomChannels::applyFetchChannelsResponse(const WorkerResponse &response)
{
  fetchChannelsPtr->set(false);

  if (!response.localError.empty()) {
    setError(response.localError);
    channelsRetryAt = Clock::now() + channelsRetryDelay;
    channelsFetchFailed = true;
    return;
  }

  if (sentWithReplacedToken(response)) {
    enqueueFetchChannels(true);
    return;
  }

  if (!response.apiResponse.transportOk || !jsonStatusSuccess(response.apiResponse.body)) {
    const string apiMessage = jsonStringOrEmpty(response.apiResponse.body, "message");
    setError(apiMessage.empty() ?
      (response.apiResponse.error.empty() ? "fetch channels failed" : response.apiResponse.error) :
      apiMessage);
    channelsRetryAt = Clock::now() + channelsRetryDelay;
    // an expired access token is renewed and the fetch repeated: still loading rather than failed
    if (!handleAccessTokenRejected(response)) {
      channelsFetchFailed = true;
    }
    return;
  }

  if (response.apiResponse.body.contains("channels") && response.apiResponse.body["channels"].is_array()) {
    channelsPtr->set(response.apiResponse.body["channels"]);
  }

  lastChannelsFetchAt = Clock::now();
  pendingFetchAfterRefresh = false;
  channelsLoaded = true;
  channelsFetchFailed = false;
  setError("");
}

void CustomChannels::applyPlayNowResponse(const WorkerResponse &response)
{
  if (response.forceNext) {
    nextPtr->set(false);
    nextPending = false;
  }

  auto markAutoFailure = [&]() {
    if (!response.fromAutomation) {
      return;
    }

    ++consecutiveAutoNextFailures;
    if (consecutiveAutoNextFailures >= maxAutoNextFailures) {
      playPtr->set(false);
      setError("Auto-next failed repeatedly; playback stopped");
    }
  };

  if (!response.localError.empty()) {
    setError(response.localError);
    markAutoFailure();
    return;
  }

  if (sentWithReplacedToken(response)) {
    if (enqueuePlayNow(response.forceNext, response.fromAutomation) && response.forceNext) {
      nextPending = true;
    }
    return;
  }

  if (!response.apiResponse.transportOk || !jsonStatusSuccess(response.apiResponse.body)) {
    const string apiMessage = jsonStringOrEmpty(response.apiResponse.body, "message");
    setError(apiMessage.empty() ?
      (response.apiResponse.error.empty() ? "now playing request failed" : response.apiResponse.error) :
      apiMessage);
    // an expired access token is renewed; play stays requested, so playback starts once it has been
    if (!handleAccessTokenRejected(response)) {
      markAutoFailure();
    }
    return;
  }

  const string streamUrl = jsonStringOrEmpty(response.apiResponse.body, "url");
  if (streamUrl.empty()) {
    setError("Now Playing response did not include a URL");
    markAutoFailure();
    return;
  }

  lastNowPlaying = response.apiResponse.body;
  nowPlayingPtr->set(lastNowPlaying);

  if (playback == nullptr) {
    setError("Playback process unavailable");
    markAutoFailure();
    return;
  }

  if (response.forceNext) {
    if (!playback->stop()) {
      setError("Failed to stop existing playback process");
      markAutoFailure();
      return;
    }
  }

  if (!setMixerVolume(volumePtr->get())) {
    volumeRestorePending = true;
    setError("Waiting for net_audio volume restore before playback");
    markAutoFailure();
    return;
  }

  volumeRestorePending = false;

  if (!playback->start(streamUrl)) {
    setError("Failed to start local playback process");
    markAutoFailure();
    return;
  }

  lastAutoNextAttemptAt = Clock::now();
  playPtr->set(true);
  consecutiveAutoNextFailures = 0;
  setError("");
}

void CustomChannels::drainWorkerResponses()
{
  std::deque<WorkerResponse> drained;
  {
    std::lock_guard<std::mutex> lock(workerMutex);
    drained.swap(responseQueue);
  }

  for (auto &response : drained)
  {
    {
      std::lock_guard<std::mutex> lock(workerMutex);
      const size_t idx = requestKindIndex(response.kind);
      if (inflightCounts[idx] > 0) {
        --inflightCounts[idx];
      }

      if (response.epoch != workerEpoch) {
        continue;
      }
    }

    switch (response.kind)
    {
      case WorkerRequestKind::RegisterListener:
        applyRegisterListenerResponse(response);
        break;

      case WorkerRequestKind::ExchangeAuthCode:
        applyExchangeAuthCodeResponse(response);
        break;

      case WorkerRequestKind::RefreshToken:
        applyRefreshTokenResponse(response);
        break;

      case WorkerRequestKind::FetchChannels:
        applyFetchChannelsResponse(response);
        break;

      case WorkerRequestKind::PlayNow:
        applyPlayNowResponse(response);
        break;

      case WorkerRequestKind::Count:
        break;
    }
  }
}

void CustomChannels::startAlbumArtDownload(const std::string &url, const std::string &fallbackUrl)
{
  albumArtDownload = std::async(std::launch::async, [url, fallbackUrl]() {
    AlbumArtDownload r;
    r.url = url;
    r.fetchedUrl = url;
    r.file = AlbumArtFiles::download("customChannels", url);
    // the server does not have every size for every album
    if (r.file.empty() && !fallbackUrl.empty() && fallbackUrl != url) {
      r.fetchedUrl = fallbackUrl;
      r.file = AlbumArtFiles::download("customChannels", fallbackUrl);
    }
    return r;
  });
}

// Mirrors nowPlaying.metadata into the track* elements and keeps the album art file in step with the album art URL
void CustomChannels::syncTrackElements()
{
  const bool enabled = enabledPtr->get();
  json md = json::object();
  if (enabled && lastNowPlaying.is_object() && lastNowPlaying.contains("metadata") && lastNowPlaying["metadata"].is_object())
    md = lastNowPlaying["metadata"];

  trackTitlePtr->set(jsonStringOrEmpty(md, "title"));
  trackArtistPtr->set(jsonStringOrEmpty(md, "artist"));
  trackAlbumPtr->set(jsonStringOrEmpty(md, "album"));

  // the largest album art the server has
  const string smallUrl = jsonStringOrEmpty(md, "albumart_small");
  const string largeUrl = jsonStringOrEmpty(md, "albumart_large");
  const string url = largeUrl.empty() ? smallUrl : largeUrl;
  const string fallbackUrl = largeUrl.empty() ? string() : smallUrl;

  // a finished download: publish it when it is still what is wanted, drop it otherwise
  if (albumArtDownload.valid() && albumArtDownload.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    const AlbumArtDownload r = albumArtDownload.get();
    if (r.url == url && !r.file.empty()) {
      AlbumArtFiles::remove(albumArtShownFile);
      albumArtShownUrl = r.url;
      albumArtShownFetchedUrl = r.fetchedUrl;
      albumArtShownFile = r.file;
    } else {
      AlbumArtFiles::remove(r.file);
      // failed (not merely outdated): try again in a while
      albumArtRetryAt = (r.url == url) ? Clock::now() + std::chrono::seconds(15) : std::chrono::steady_clock::time_point{};
    }
  }

  if (url.empty()) {
    // no album art for the track (or not enabled): clear what is published
    AlbumArtFiles::remove(albumArtShownFile);
    albumArtShownFile.clear();
    albumArtShownUrl.clear();
    albumArtShownFetchedUrl.clear();
  } else if (!albumArtDownload.valid() && url != albumArtShownUrl && Clock::now() >= albumArtRetryAt) {
    startAlbumArtDownload(url, fallbackUrl);
  }

  trackAlbumArtPtr->set(albumArtShownFile);
  trackAlbumArtUrlPtr->set(albumArtShownFetchedUrl);
}

void CustomChannels::update(bool sensorsOnly, bool refreshVolatileElements)
{
  (void)refreshVolatileElements;
  drainWorkerResponses();
  syncTrackElements();
  updatePlaybackState();
  updateLibraryState();

  const bool nowEnabled = enabledPtr->get();

  if (sensorsOnly)
  {
    isPlayingPtr->set(nowEnabled && playback != nullptr && playback->isRunning());
  }
  else // non-sensors
  {
    if (enabledPtr->isModified() && nowEnabled && !wasEnabled) {
      pendingBootstrapRefresh = true;
      volumeRestorePending = true;
      lastVolumeRestoreAttemptAt = {};
      consecutiveAutoNextFailures = 0;
      lastAutoNextAttemptAt = {};
    }
    wasEnabled = nowEnabled;

    if (unpairPtr->isModified() && unpairPtr->get()) {
      unpair();
      unpairPtr->set(false);
    }

    if (!enabledPtr->get())
    {
      websiteReachablePtr->set(false);
      lastWebsiteReachable = false;
      websiteReachabilityKnown = false;
      lastWebsiteReachabilityCheckAt = {};
      cancelPendingWork();
      if (playback != nullptr)
        playback->stop();
      playPtr->set(false);
      mutePtr->set(false);
      nextPtr->set(false);
      registerListenerPtr->set(false);
      exchangeAuthCodePtr->set(false);
      refreshTokenPtr->set(false);
      fetchChannelsPtr->set(false);
      lastErrorPtr->reset();
      authUrlPtr->reset();
      zonePtr->reset();
      formatPtr->reset();
      channelsPtr->reset();
      nowPlayingPtr->reset();
      lastNowPlaying = json::object();
      isPlayingPtr->reset();
      pendingFetchAfterRefresh = false;
      pendingBootstrapRefresh = false;
      consecutiveAutoNextFailures = 0;
      lastAutoNextAttemptAt = {};
      nextPending = false;
      channelsLoaded = false;
      channelsFetchFailed = false;
      // the refresh token can expire while disabled (nothing refreshes it then)
      if (statusPtr->get() == "authenticated" && refreshTokenExpired()) {
        statusPtr->set("auth_required");
      }
      return;
    }
    if (registerListenerPtr->isModified() && registerListenerPtr->get()) {
      enqueueRegisterListener(false);
    }

    if (exchangeAuthCodePtr->isModified() && exchangeAuthCodePtr->get()) {
      enqueueExchangeAuthCode(false);
    }

    if (refreshTokenPtr->isModified() && refreshTokenPtr->get()) {
      enqueueRefreshToken(false);
    }

    if (fetchChannelsPtr->isModified() && fetchChannelsPtr->get()) {
      enqueueFetchChannels(false);
    }

    if (playPtr->isModified()) {
      if (playPtr->get()) {
        // Treat explicit user play as a fresh recovery attempt.
        consecutiveAutoNextFailures = 0;
        lastAutoNextAttemptAt = {};
        loadingTimeout.restart();
        enqueuePlayNow(false, false);
      } else {
        if (playback != nullptr && !playback->stop()) {
          setError("Failed to stop local playback process");
        }
      }
    }

    if (nextPtr->isModified() && nextPtr->get()) {
      nextPending = enqueuePlayNow(true, false);
      loadingTimeout.restart();
    }

    if (volumePtr->isModified()) {
      volumeRestorePending = true;
      lastVolumeRestoreAttemptAt = {};
    }

    if (mutePtr->isModified()) {
      volumeRestorePending = true;
      lastVolumeRestoreAttemptAt = {};
    }
  }

  runAutomation();
}

void CustomChannels::runAutomation()
{
  if (!enabledPtr->get() || playback == nullptr) {
    websiteReachablePtr->set(false);
    lastWebsiteReachable = false;
    websiteReachabilityKnown = false;
    lastWebsiteReachabilityCheckAt = {};
    return;
  }

  const auto now = Clock::now();
  const bool isRunning = playback->isRunning();

  // The probe does blocking DNS/connect, so run it off the io_context (LVGL) thread.
  if (websiteReachabilityProbe.valid() &&
      websiteReachabilityProbe.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    lastWebsiteReachable = websiteReachabilityProbe.get();
    websiteReachabilityKnown = true;
    websiteReachablePtr->set(lastWebsiteReachable);
  }
  if (!websiteReachabilityProbe.valid() &&
      (lastWebsiteReachabilityCheckAt.time_since_epoch().count() == 0 ||
       (now - lastWebsiteReachabilityCheckAt) >= websiteReachabilityProbeInterval)) {
    lastWebsiteReachabilityCheckAt = now;
    const string probeUrl = apiUrl.empty() ? "https://pro.customchannels.net" : apiUrl;
    websiteReachabilityProbe = std::async(std::launch::async, [probeUrl]() {
      return isWebsiteReachable(probeUrl);
    });
  }

  if (!websiteReachabilityKnown) {
    return;
  }

  if (!lastWebsiteReachable) {
    if (isRunning) {
      if (!playback->stop()) {
        setError("Provider unreachable and playback stop failed");
      }
    }
    if (playPtr->get()) {
      // Keep play intent latched so automation can resume when connectivity returns.
      setError("Provider unreachable; waiting for automatic resume");
    }
    isPlayingPtr->set(false);
    return;
  }

  if (volumeRestorePending) {
    if (lastVolumeRestoreAttemptAt.time_since_epoch().count() == 0 ||
        (now - lastVolumeRestoreAttemptAt) >= Seconds(1)) {
      lastVolumeRestoreAttemptAt = now;
      if (setMixerVolume(volumePtr->get())) {
        volumeRestorePending = false;
      }
    }
  }

  const bool hasRefreshToken = !refreshTokenValuePtr->get().empty();
  const bool hasAccessToken = !accessTokenPtr->get().empty();
  if ((pendingBootstrapRefresh || (hasRefreshToken && !hasAccessToken)) && hasRefreshToken) {
    const bool refreshDue = lastRefreshAttemptAt.time_since_epoch().count() == 0 ||
      (now - lastRefreshAttemptAt) >= Seconds(5);
    if (refreshDue && !hasPendingOrInFlight(WorkerRequestKind::RefreshToken)) {
      if (enqueueRefreshToken(true)) {
        pendingBootstrapRefresh = false;
      }
    }
  } else if (isAuthenticated()) {
    // Tokens last a day and a refresh revokes the access token in use, so refresh only when it is about to expire
    // (every autoRefreshInterval when the expiry is unknown)
    const auto sinceRefresh = now - lastRefreshAttemptAt;
    std::chrono::system_clock::time_point accessExpiresAt;
    const bool refreshDue = parseUtcTimestamp(accessExpiresAtPtr->get(), accessExpiresAt) ?
      std::chrono::system_clock::now() >= accessExpiresAt - accessRefreshLeadTime && sinceRefresh >= expiringRefreshRetryDelay :
      sinceRefresh >= autoRefreshInterval;
    if (refreshDue) {
      if (!hasPendingOrInFlight(WorkerRequestKind::RefreshToken)) {
        enqueueRefreshToken(true);
      }
    }

    const bool channelsDue = now >= channelsRetryAt && (pendingFetchAfterRefresh ||
      lastChannelsFetchAt.time_since_epoch().count() == 0 ||
               (now - lastChannelsFetchAt) >= autoChannelsFetchInterval ||
               channelsPtr->get().empty());
    if (channelsDue && !hasPendingOrInFlight(WorkerRequestKind::FetchChannels)) {
      enqueueFetchChannels(true);
    }
  }

  if (!isRunning && playPtr->get() && isAuthenticated() && channelIdPtr->get() != 0) {
    if (lastAutoNextAttemptAt.time_since_epoch().count() == 0 ||
        (now - lastAutoNextAttemptAt) >= autoNextRetryDelay) {
      if (!hasPendingOrInFlight(WorkerRequestKind::PlayNow)) {
        lastAutoNextAttemptAt = now;
        enqueuePlayNow(false, true);
      }
    }
  } else if (isRunning) {
    consecutiveAutoNextFailures = 0;
  }
}

bool CustomChannels::isAuthenticated() const
{
  return !accessTokenPtr->get().empty() && !refreshTokenValuePtr->get().empty();
}

void CustomChannels::unpair()
{
  clearAccount();
  reauthRequiredPtr->set(false);
  channelIdPtr->reset();
  authCodePtr->reset();
  authUrlPtr->reset();
  statusPtr->set(client != nullptr && client->isConfigured() ? "not_configured" : "firmware_error");
  if (client != nullptr && client->isConfigured())
    lastErrorPtr->set("");
}

// Forgets the tokens and what was fetched with them, and stops playback
void CustomChannels::clearAccount()
{
  // drops queued requests and makes in-flight responses stale, so a token refresh cannot bring the tokens back
  cancelPendingWork();
  if (playback != nullptr)
    playback->stop();
  playPtr->set(false);
  nextPtr->set(false);
  registerListenerPtr->set(false);
  exchangeAuthCodePtr->set(false);
  refreshTokenPtr->set(false);
  fetchChannelsPtr->set(false);
  accessTokenPtr->set("");
  refreshTokenValuePtr->set("");
  accessExpiresAtPtr->set("");
  refreshExpiresAtPtr->set("");
  channelsPtr->reset();
  nowPlayingPtr->reset();
  lastNowPlaying = json::object();
  isPlayingPtr->reset();
  pendingBootstrapRefresh = false;
  pendingFetchAfterRefresh = false;
  lastRefreshAttemptAt = {};
  lastRefreshSuccessAt = {};
  lastChannelsFetchAt = {};
  channelsRetryAt = {};
  consecutiveAutoNextFailures = 0;
  lastAutoNextAttemptAt = {};
  nextPending = false;
  channelsLoaded = false;
  channelsFetchFailed = false;
}

// See the playbackState element
void CustomChannels::updatePlaybackState()
{
  const auto now = Clock::now();
  const bool enabled = enabledPtr->get();
  if (!enabled) {
    nextPending = false;
  }
  const bool audio = enabled && playback != nullptr && playback->audioRunning();
  const bool unreachable = websiteReachabilityKnown && !lastWebsiteReachable;
  const PlaybackState actual = audio ? PlaybackState::Playing : PlaybackState::Stopped;
  const bool loading = enabled && playPtr->get() && channelIdPtr->get() != 0 && !unreachable && (nextPending || !audio);
  bool timedOut = false;
  const PlaybackState state = loadingTimeout.apply(loading ? PlaybackState::Loading : actual, actual, now, timedOut);
  if (timedOut) {
    nextPending = false;
    if (lastErrorPtr->get().empty()) {
      setError("Custom Channels playback did not start within 15 s");
    }
  }
  playbackStatePtr->set(toString(state));
}

// See the libraryState element
void CustomChannels::updateLibraryState()
{
  LibraryState state = LibraryState::Loading;
  if (!enabledPtr->get() || refreshTokenValuePtr->get().empty()) {
    state = LibraryState::Unavailable;
  } else if (channelsLoaded) {
    state = LibraryState::Loaded;
  } else if (channelsFetchFailed) {
    state = LibraryState::Error;
  }
  libraryStatePtr->set(toString(state));
}

// The server rejected the refresh token: the user must sign in again. channelId is kept for after that.
void CustomChannels::requireReauth(const string &msg)
{
  clearAccount();
  reauthRequiredPtr->set(true);
  statusPtr->set("auth_required");
  setError(msg.empty() ? "Sign-in expired; user must reauthorize" : msg);
}

// When the server rejected the access token a request was sent with, drops it so that runAutomation() gets a new one
// with the refresh token right away. Not when a refresh just gave it (the server would only reject it again).
bool CustomChannels::handleAccessTokenRejected(const WorkerResponse &response)
{
  if (!accessTokenRejected(response.apiResponse) || response.accessToken != accessTokenPtr->get() ||
      refreshTokenValuePtr->get().empty()) {
    return false;
  }
  if (lastRefreshSuccessAt.time_since_epoch().count() != 0 &&
      Clock::now() - lastRefreshSuccessAt < accessRejectAfterRefreshGrace) {
    return false;
  }
  accessTokenPtr->set("");
  pendingBootstrapRefresh = true;
  lastRefreshAttemptAt = {};
  return true;
}

// The server rejected the access token a request was sent with, but a refresh has replaced (and so revoked) that
// token since: not an error, the request is to be sent again with the new one
bool CustomChannels::sentWithReplacedToken(const WorkerResponse &response) const
{
  return accessTokenRejected(response.apiResponse) && !accessTokenPtr->get().empty() &&
    response.accessToken != accessTokenPtr->get();
}

// Only from the device clock, so the server has the last word (see loadConfiguration())
bool CustomChannels::refreshTokenExpired() const
{
  std::chrono::system_clock::time_point expiresAt;
  return parseUtcTimestamp(refreshExpiresAtPtr->get(), expiresAt) && std::chrono::system_clock::now() >= expiresAt;
}

void CustomChannels::setError(const string &msg)
{
  lastErrorPtr->set(msg);
}

bool CustomChannels::setMixerVolume(uint32_t percent)
{
  const uint32_t requested = percent > 100 ? 100 : percent;
  const uint32_t effective = mutePtr->get() ? 0U : requested;
  const int normalized = static_cast<int>(effective);
  const string command =
    "amixer -D net_audio sset 'NetAudio' " + std::to_string(normalized) + "% >/tmp/customchannels-amixer.log 2>&1";
  if (std::system(command.c_str()) == 0) {
    return true;
  }

  // net_audio is an ALSA softvol device: its 'NetAudio' control does not exist until the pcm has been opened once
  // after boot (e.g. on the first boot of a freshly flashed image, before anything has played). Open it briefly with
  // ~25 ms of silence to create the control, then retry.
  std::system("dd if=/dev/zero bs=4800 count=1 2>/dev/null | aplay -q -D net_audio -t raw -f S16_LE -r 48000 -c 2 >/dev/null 2>&1");
  return std::system(command.c_str()) == 0;
}
