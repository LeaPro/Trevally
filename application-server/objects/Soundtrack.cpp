#include "objects.h"
#include "AlbumArtFiles.h"
#include "ExternalServiceName.h"
#include <Common.h>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <thread>
#include <chrono>
#include <vector>
#include <cstdlib>
#include <stdexcept>
#include <unistd.h>

using std::string;

#if SOUNDTRACK_ENABLED

Soundtrack::Soundtrack(string path, Object *parent)
  : LeafObject(path, parent),
    sourceTypeMap({{0, "playlist"}, {1, "schedule"}})
{
  string name;
  name = "enable"; elements[name] = enabledPtr = std::make_shared<BoolControl>(path + "/" + name, this, false);
  name = "lastError"; elements[name] = lastErrorPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 512);
  name = "troubles"; elements[name] = troublesPtr = std::make_shared<JsonSensor>(path + "/" + name, this, json::array());
  name = "sdkReady"; elements[name] = sdkReadyPtr = std::make_shared<BoolSensor>(path + "/" + name, this, false);
  name = "websiteReachable"; elements[name] = websiteReachablePtr = std::make_shared<BoolSensor>(path + "/" + name, this, false);

  // paired / authStatus: while enabled, from the SDK. While disabled (the SDK runs only while enabled) they are refreshed
  // at startup and every hour by starting the SDK briefly, paused and without the audio output; authStatus is unknown
  // until the first check has an answer (it gives up after 30 s).
  name = "paired"; elements[name] = pairedPtr = std::make_shared<BoolSensor>(path + "/" + name, this, false);
  // Persisted: the last pairing the SDK reported. Only a definite auth status changes it, see syncSensorState() and
  // stepStatusCheck().
  name = "lastPaired"; elements[name] = lastPairedPtr = std::make_shared<BoolControl>(path + "/" + name, this, false);
  name = "authStatus"; elements[name] = authStatusPtr = std::make_shared<StringSensor>(path + "/" + name, this, "unknown");
  name = "deviceId"; elements[name] = deviceIdPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 256);
  name = "pairCode"; elements[name] = pairCodePtr = std::make_shared<StringControl>(path + "/" + name, this, "", 16, false, true);
  name = "pair"; elements[name] = pairPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);
  name = "unpair"; elements[name] = unpairPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);

  name = "soundzone"; elements[name] = soundzonePtr = std::make_shared<JsonSensor>(path + "/" + name, this, json::object());
  name = "library"; elements[name] = libraryPtr = std::make_shared<JsonSensor>(path + "/" + name, this, json::array());
  name = "playFromSourceId"; elements[name] = playFromSourceIdPtr = std::make_shared<StringControl>(path + "/" + name, this, "", 256, false, true);
  name = "playFromSourceType"; elements[name] = playFromSourceTypePtr = std::make_shared<EnumControl>(path + "/" + name, this, 0, 1, 0, sourceTypeMap, false, true);
  name = "playFromNow"; elements[name] = playFromNowPtr = std::make_shared<BoolControl>(path + "/" + name, this, true, false, true);

  name = "currentSource"; elements[name] = currentSourcePtr = std::make_shared<JsonSensor>(path + "/" + name, this, json::object());
  name = "currentTrack"; elements[name] = currentTrackPtr = std::make_shared<JsonSensor>(path + "/" + name, this, json::object());
  // Common track schema, same as bluetooth and customChannels. trackAlbumArt is the path of the album art file (the SDK
  // delivers a single image); the file name changes with every new image; empty until the SDK has it.
  name = "trackTitle"; elements[name] = trackTitlePtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 128);
  name = "trackArtist"; elements[name] = trackArtistPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 128);
  name = "trackAlbum"; elements[name] = trackAlbumPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 128);
  name = "trackAlbumArt"; elements[name] = trackAlbumArtPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 64);
  // URL (on the Soundtrack CDN) the trackAlbumArt image was fetched from; empty whenever trackAlbumArt is
  name = "trackAlbumArtUrl"; elements[name] = trackAlbumArtUrlPtr = std::make_shared<StringSensor>(path + "/" + name, this, "", 1024);
  // Length of the current track and how far into it playback is, in whole seconds; 0 when there is no track
  name = "trackDuration"; elements[name] = trackDurationPtr = std::make_shared<UInt32Sensor>(path + "/" + name, this, 0, __UINT32_MAX__, 0, "s");
  name = "trackPosition"; elements[name] = trackPositionPtr = std::make_shared<UInt32Sensor>(path + "/" + name, this, 0, __UINT32_MAX__, 0, "s");
  name = "isPlaying"; elements[name] = isPlayingPtr = std::make_shared<BoolSensor>(path + "/" + name, this, false);
  // playbackState: "playing" (the track's position advances), "paused", "stopped", or "loading" from a play, pause, next or
  // play-from command until it has taken effect, and while playing but the position has not moved for 3 s (buffering);
  // loading lasts at most 15 s (then lastError is set). "stopped" while not enabled.
  name = "playbackState"; elements[name] = playbackStatePtr = std::make_shared<StringSensor>(path + "/" + name, this, "stopped", 16);
  // libraryState: "loaded" once library has been fetched (it may be empty), "loading" before that (also while the SDK starts),
  // "error" when fetching has kept failing for 10 s (retried automatically), "unavailable" while not enabled or not paired.
  name = "libraryState"; elements[name] = libraryStatePtr = std::make_shared<StringSensor>(path + "/" + name, this, "unavailable", 16);
  name = "play"; elements[name] = playPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, true, true);
  name = "next"; elements[name] = nextPtr = std::make_shared<BoolControl>(path + "/" + name, this, false, false, true);
  name = "volume"; elements[name] = volumePtr = std::make_shared<UInt32Control>(path + "/" + name, this, 0, 100, 100, "percent");
  name = "mute"; elements[name] = mutePtr = std::make_shared<BoolControl>(path + "/" + name, this, false);
}

Soundtrack::~Soundtrack()
{
  shutdownSdk();
}

void Soundtrack::initialize()
{
  LeafObject::initialize();
  wasEnabled = enabledPtr->get();
  restorePlayStatePending = wasEnabled && playPtr->get();
  if (!wasEnabled)
  {
    nextStatusCheck = std::chrono::steady_clock::now(); // read paired / authStatus right away
  }
}

extern "C" {
#include "audio_output_callbacks.h"
#include "splayerapi/splayerapi-5.h"
#include "splayerapi/splayer_auth_api-1.h"
#include "splayerapi/splayer_controls_api-3.h"
#include "splayerapi/splayer_library_api-1.h"
#include "splayerapi/splayer_metadata_api-4.h"
#include "splayerapi/splayer_options_api-1.h"
#include "splayerapi/splayer_troubles_api-2.h"
}

namespace {
constexpr std::chrono::hours STATUS_CHECK_INTERVAL{1};
constexpr std::chrono::seconds STATUS_CHECK_TIMEOUT{30};

bool isNetAudioPlaybackVolumeReady()
{
  return std::system("amixer -D net_audio cget name='NetAudio Playback Volume' >/dev/null 2>&1") == 0;
}

const char *chooseCacheDir()
{
  if (access("/mnt/data", W_OK) == 0)
  {
    return "/mnt/data/soundtrack-cache";
  }
  return "/tmp/soundtrack-cache";
}

}

bool Soundtrack::initializeSdk(bool initiallyPaused)
{
  if (sdkInitialized)
  {
    return true;
  }

  const bool netAudioControlReadyAtStartup = isNetAudioPlaybackVolumeReady();

  api = &SPLAYER_API;
  controlsApi = api->get_controls_api();
  authApi = api->get_auth_api();
  metadataApi = api->get_metadata_api();
  libraryApi = api->get_library_api();
  troublesApi = api->get_troubles_api();

  if (controlsApi == nullptr || authApi == nullptr || metadataApi == nullptr || libraryApi == nullptr || troublesApi == nullptr)
  {
    sdkReadyPtr->set(false);
    lastErrorPtr->set("Soundtrack API module lookup failed");
    return false;
  }

  audioCallbacks = audio_api_allocate();
  if (audioCallbacks == nullptr)
  {
    sdkReadyPtr->set(false);
    lastErrorPtr->set("Soundtrack audio callback allocation failed");
    return false;
  }

  splayer_config_t config = {SPLAYER_SDK_VERSION};
  const std::string vendorDeviceName = externalServiceName();
  config.audio_api_callbacks = audioCallbacks;
  config.diskcache_dir = chooseCacheDir();
  config.diskcache_max_mb = 1024;
  config.diskcache_remain_mb = 256;
  config.output_sample_channels = 2;
  config.output_sample_rate = 48000;
  config.vendor_device_name = vendorDeviceName.c_str();
  config.app_version = "1.0";
  config.disable_audio_caching = false;

  int rc = -1;
  const splayer_options_api *optionsApi = initiallyPaused ? api->get_options_api() : nullptr;
  splayer_options_t *options = optionsApi != nullptr ? optionsApi->create() : nullptr;
  if (options != nullptr)
  {
    optionsApi->set_initially_paused(options, true);
    rc = api->create_with_options(config, &splayer, options);
    optionsApi->free(options);
  }
  else
  {
    rc = api->create(config, &splayer);
  }
  if (rc != 0 || splayer == nullptr)
  {
    sdkReadyPtr->set(false);
    lastErrorPtr->set("Soundtrack SDK create failed");
    return false;
  }

  sdkInitialized = true;
  sdkReadyPtr->set(true);
  if (netAudioControlReadyAtStartup || isNetAudioPlaybackVolumeReady())
  {
    lastErrorPtr->set("");
  }
  else
  {
    lastErrorPtr->set("Soundtrack started before net_audio softvol control materialized");
  }
  return true;
}

void Soundtrack::shutdownSdk()
{
  if (!sdkInitialized || api == nullptr)
  {
    if (audioCallbacks != nullptr)
    {
      free(audioCallbacks);
      audioCallbacks = nullptr;
    }
    return;
  }

  if (splayer != nullptr)
  {
    api->request_exit(splayer, SPLAYER_EXIT_NORMAL);
    for (int i = 0; i < 20 && !api->should_exit(splayer); ++i)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    api->free(splayer);
    splayer = nullptr;
  }

  if (audioCallbacks != nullptr)
  {
    free(audioCallbacks);
    audioCallbacks = nullptr;
  }

  sdkInitialized = false;
  sdkReadyPtr->set(false);
}

void Soundtrack::update(bool sensorsOnly, bool refreshVolatileElements)
{
  (void)refreshVolatileElements;

  const bool nowEnabled = enabledPtr->get();

  if (!nowEnabled)
  {
    const auto now = std::chrono::steady_clock::now();
    if (wasEnabled)
    {
      nextStatusCheck = now + STATUS_CHECK_INTERVAL; // paired / authStatus are current as of now
    }
    websiteReachablePtr->set(false);
    if (unpairPtr->isModified() && unpairPtr->get())
    {
      requestUnpair();
      unpairPtr->set(false);
    }
    const bool unpairing = stepUnpair();
    const bool checking = stepStatusCheck(now);
    if (unpairing || checking)
    {
      // the SDK runs only for the unpair / status check (started paused): keep it from playing
      if (controlsApi->is_playing(splayer) != 0)
      {
        controlsApi->pause(splayer);
      }
    }
    else if (sdkInitialized)
    {
      shutdownSdk();
    }
    playPtr->set(false);
    mutePtr->set(false);
    isPlayingPtr->set(false);
    restorePlayStatePending = false;
    wasEnabled = false;
    clearTrack();
    pendingCommand = PendingCommand::None;
    loadingTimeout.restart();
    // the SDK is recreated when enabled again: fetch the library anew then
    wasPaired = false;
    libraryRefreshNeeded = true;
    libraryFetchInProgress = false;
    libraryLoaded = false;
    libraryFetchFailed = false;
    playbackStatePtr->set(toString(PlaybackState::Stopped));
    libraryStatePtr->set(toString(LibraryState::Unavailable));
    return;
  }

  // The probe does blocking DNS/connect, so run it off the io_context (LVGL) thread.
  if (reachabilityProbe.valid() &&
      reachabilityProbe.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
  {
    websiteReachablePtr->set(reachabilityProbe.get());
  }
  if (!reachabilityProbe.valid())
  {
    const auto now = std::chrono::steady_clock::now();
    if (now - lastReachabilityProbe >= std::chrono::seconds(5))
    {
      lastReachabilityProbe = now;
      reachabilityProbe = std::async(std::launch::async, []() {
        return isWebsiteReachable("https://app.soundtrack.io");
      });
    }
  }

  if (!wasEnabled && nowEnabled)
  {
    restorePlayStatePending = playPtr->get();
    statusCheckRunning = false; // the SDK reports the status itself while enabled
    nextStatusCheck = {};
    if (!initializeSdk())
    {
      libraryStatePtr->set(toString(LibraryState::Error));
      return;
    }
  }
  wasEnabled = nowEnabled;

  if (!sdkInitialized)
  {
    if (!initializeSdk())
    {
      libraryStatePtr->set(toString(LibraryState::Error));
      return;
    }
  }

  if (!sdkInitialized || splayer == nullptr)
  {
    return;
  }

  // loop_iteration() is deprecated and blocks ~100 ms per call, starving LVGL;
  // the SDK drives itself with internal threads.

  syncPairingResult();
  stepUnpair();
  applyRestoredPlayState();

  if (sensorsOnly)
  {
    syncSensorState();
  }
  else
  {
    handleControls();
  }
}

void Soundtrack::applyRestoredPlayState()
{
  if (!restorePlayStatePending)
  {
    return;
  }

  if (!sdkInitialized || splayer == nullptr)
  {
    return;
  }

  if (authApi->get_auth_status(splayer) != SPLAYER_AUTH_STATUS_PAIRED)
  {
    return;
  }

  const bool wantsPlay = playPtr->get();
  const int rc = wantsPlay ? controlsApi->play(splayer) : controlsApi->pause(splayer);
  if (rc != 0)
  {
    lastErrorPtr->set(wantsPlay ? "Soundtrack restore play failed" : "Soundtrack restore pause failed");
    return;
  }

  if (wantsPlay)
  {
    startPendingCommand(PendingCommand::Play);
  }
  restorePlayStatePending = false;
}

void Soundtrack::syncSensorState()
{
  if (!sdkInitialized || splayer == nullptr)
  {
    return;
  }

  const int authStatus = static_cast<int>(authApi->get_auth_status(splayer));
  authStatusPtr->set(authStatusToString(authStatus));
  pairedPtr->set(authStatus == SPLAYER_AUTH_STATUS_PAIRED);
  if (authStatus == SPLAYER_AUTH_STATUS_PAIRED)
  {
    lastPairedPtr->set(true);
  }
  else if (authStatus == SPLAYER_AUTH_STATUS_NOT_PAIRED)
  {
    lastPairedPtr->set(false);
  }
  const bool sdkPlaying = controlsApi->is_playing(splayer) != 0;
  isPlayingPtr->set(sdkPlaying);
  if (sdkPlaying && !playPtr->get())
  {
    // The SDK is playing although play is false (e.g. a fresh session after re-enable started on its own). handleControls()
    // only runs for a stale leaf and a UI write of the unchanged play=false never makes it stale, so request it here so
    // its force-pause runs; otherwise isPlaying stays true and the play button cannot recover.
    stale = true;
  }

  const int volume = controlsApi->get_volume(splayer);
  // Not while a volume write is waiting for handleControls(): a write from the target UI is only marked modified, and
  // the sensors tick runs this before handleControls(), so it would put the SDK's old volume back over the new one.
  if (volume >= 0 && volume <= 100 && !mutePtr->get() && !volumePtr->isModified(false))
  {
    volumePtr->set(static_cast<uint32_t>(volume));
  }

  splayer_soundzone_t *soundzone = authApi->get_soundzone(splayer);
  if (soundzone != nullptr)
  {
    json zone = json::object();
    zone["id"] = soundzone->id == nullptr ? "" : soundzone->id;
    zone["name"] = soundzone->name == nullptr ? "" : soundzone->name;
    soundzonePtr->set(zone);
    authApi->free_soundzone(soundzone);
  }

  if (libraryApi != nullptr)
  {
    const bool paired = authStatus == SPLAYER_AUTH_STATUS_PAIRED;
    if (!paired)
    {
      if (wasPaired)
      {
        libraryApi->reset_library(splayer);
      }
      libraryPtr->set(json::array());
      currentSourcePtr->set(json::object());
      wasPaired = false;
      libraryRefreshNeeded = true;
      libraryFetchInProgress = false;
      libraryAccumulated = json::array();
      libraryLoaded = false;
      libraryFetchFailed = false;
    }
    else
    {
      if (!wasPaired)
      {
        libraryRefreshNeeded = true;
      }
      wasPaired = true;

      const splayer_async_status_t status = libraryApi->get_library_status(splayer);
      if (libraryRefreshNeeded && !libraryFetchInProgress && status == SPLAYER_ASYNC_IDLE)
      {
        libraryApi->reset_library(splayer);
        libraryAccumulated = json::array();
        if (libraryApi->fetch_library(splayer, 50) == 0)
        {
          libraryFetchInProgress = true;
        }
      }

      if (libraryFetchInProgress && status == SPLAYER_ASYNC_READY)
      {
        splayer_library_result_t *result = nullptr;
        if (libraryApi->consume_library_result(splayer, &result) == 0 && result != nullptr)
        {
          const int count = libraryApi->get_result_count(result);
          for (int i = 0; i < count; ++i)
          {
            const splayer_music_source_t *source = libraryApi->get_library_result_item(result, i);
            if (source == nullptr)
            {
              continue;
            }

            json entry = json::object();
            entry["id"] = libraryApi->get_source_id(source) == nullptr ? "" : libraryApi->get_source_id(source);
            entry["name"] = libraryApi->get_source_name(source) == nullptr ? "" : libraryApi->get_source_name(source);
            entry["type"] = sourceTypeToString(static_cast<int>(libraryApi->get_source_type(source)));
            entry["imageUri"] = libraryApi->get_source_image_uri(source) == nullptr ? "" : libraryApi->get_source_image_uri(source);
            libraryAccumulated.push_back(entry);
          }

          const bool hasMore = libraryApi->result_has_more(result) != 0;
          libraryApi->free_library_result(result);

          if (hasMore)
          {
            if (libraryApi->fetch_library(splayer, 50) != 0)
            {
              libraryFetchInProgress = false;
              libraryRefreshNeeded = true;
              libraryFetchFailed = true;
            }
          }
          else
          {
            libraryPtr->set(libraryAccumulated);
            libraryFetchInProgress = false;
            libraryRefreshNeeded = false;
            libraryLoaded = true;
            libraryFetchFailed = false;
          }
        }
        else
        {
          libraryFetchInProgress = false;
          libraryRefreshNeeded = true;
          libraryFetchFailed = true;
        }
      }
      else if (libraryFetchInProgress && status == SPLAYER_ASYNC_ERROR)
      {
        splayer_library_result_t *result = nullptr;
        libraryApi->consume_library_result(splayer, &result);
        if (result != nullptr)
        {
          libraryApi->free_library_result(result);
        }
        libraryFetchInProgress = false;
        libraryRefreshNeeded = true;
        libraryFetchFailed = true;
      }

      splayer_music_source_t *source = libraryApi->get_current_source(splayer);
      json current = json::object();
      if (source != nullptr)
      {
        current["id"] = libraryApi->get_source_id(source) == nullptr ? "" : libraryApi->get_source_id(source);
        current["name"] = libraryApi->get_source_name(source) == nullptr ? "" : libraryApi->get_source_name(source);
        current["type"] = sourceTypeToString(static_cast<int>(libraryApi->get_source_type(source)));
        current["imageUri"] = libraryApi->get_source_image_uri(source) == nullptr ? "" : libraryApi->get_source_image_uri(source);
        libraryApi->free_source(source);
      }
      currentSourcePtr->set(current);
    }
  }

  syncMetadata();
  syncTroubles();
  updatePlaybackState(sdkPlaying);
  updateLibraryState(authStatus);

  if (api->should_exit(splayer))
  {
    lastErrorPtr->set("Soundtrack requested process exit");
  }
}

void Soundtrack::startPendingCommand(PendingCommand command)
{
  pendingCommand = command;
  pendingTrackKey = trackKey;
  pendingAt = std::chrono::steady_clock::now();
  loadingTimeout.restart();
}

// See the playbackState element
void Soundtrack::updatePlaybackState(bool sdkPlaying)
{
  using Clock = std::chrono::steady_clock;
  const auto now = Clock::now();
  // the position moves every second while the audio comes through; a new track gets as long to start
  const Clock::time_point lastProgress = std::max(trackPositionMovedAt, trackStartedAt);
  const bool progressing = lastProgress != Clock::time_point{} && now - lastProgress < std::chrono::seconds(3);
  const bool movedSincePending = trackPositionMovedAt != Clock::time_point{} && trackPositionMovedAt > pendingAt;
  switch (pendingCommand)
  {
    case PendingCommand::Play:
      if (sdkPlaying && movedSincePending)
        pendingCommand = PendingCommand::None;
      break;
    case PendingCommand::Pause:
      if (!sdkPlaying)
        pendingCommand = PendingCommand::None;
      break;
    case PendingCommand::Track:
      if (trackKey != pendingTrackKey && (!sdkPlaying || movedSincePending))
        pendingCommand = PendingCommand::None;
      break;
    case PendingCommand::None:
      break;
  }

  const bool sdkPaused = controlsApi->is_paused(splayer) != 0;
  const PlaybackState actual = sdkPlaying ? (progressing ? PlaybackState::Playing : PlaybackState::Stopped)
                               : sdkPaused ? PlaybackState::Paused
                                           : PlaybackState::Stopped;
  const bool loading = pendingCommand != PendingCommand::None || (sdkPlaying && !progressing);
  bool timedOut = false;
  const PlaybackState state = loadingTimeout.apply(loading ? PlaybackState::Loading : actual, actual, now, timedOut);
  if (timedOut)
  {
    if (lastErrorPtr->get().empty())
    {
      lastErrorPtr->set(pendingCommand == PendingCommand::Pause ? "Soundtrack pause did not take effect within 15 s"
                                                                : "Soundtrack playback did not start within 15 s");
    }
    pendingCommand = PendingCommand::None;
  }
  playbackStatePtr->set(toString(state));
}

// See the libraryState element. The first fetch after the SDK starts usually fails and the retry succeeds, so failing
// fetches count as an error only once they have kept failing for a while.
void Soundtrack::updateLibraryState(int authStatus)
{
  const auto now = std::chrono::steady_clock::now();
  if (!libraryFetchFailed)
  {
    libraryFailingSince = {};
  }
  else if (libraryFailingSince == std::chrono::steady_clock::time_point{})
  {
    libraryFailingSince = now;
  }
  const bool failing = libraryFetchFailed && now - libraryFailingSince >= std::chrono::seconds(10);
  LibraryState state = LibraryState::Loading;
  if (authStatus == SPLAYER_AUTH_STATUS_PAIRED)
  {
    state = libraryLoaded ? LibraryState::Loaded : failing ? LibraryState::Error : LibraryState::Loading;
  }
  else if (authStatus != SPLAYER_AUTH_STATUS_UNKNOWN)
  {
    state = LibraryState::Unavailable;
  }
  libraryStatePtr->set(toString(state));
}

void Soundtrack::syncPairingResult()
{
  splayer_pair_result_t *result = authApi->get_pairing_result(splayer);
  if (result == nullptr)
  {
    return;
  }

  // The SDK keeps returning the latest result, so it changes lastError only for a pairing requested here
  if (result->success)
  {
    if (result->device_id != nullptr)
    {
      deviceIdPtr->set(result->device_id);
    }
    if (pairingRequested)
    {
      lastErrorPtr->set("");
      pairingRequested = false;
    }
  }
  else if (pairingRequested)
  {
    const char *msg = result->message == nullptr ? "Soundtrack pairing failed" : result->message;
    lastErrorPtr->set(msg);
  }

  authApi->free_pairing_result(result);
}

void Soundtrack::requestUnpair()
{
  if (unpairState == UnpairState::Idle)
  {
    unpairState = UnpairState::WaitingForAuthStatus;
  }
  unpairDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
}

// Advances a requested unpair, starting the SDK if needed (when disabled). Returns true while it is still in progress.
bool Soundtrack::stepUnpair()
{
  if (unpairState == UnpairState::Idle)
  {
    return false;
  }

  if (!sdkInitialized || splayer == nullptr)
  {
    if (!initializeSdk(true))
    {
      unpairState = UnpairState::Idle;
      lastErrorPtr->set("Soundtrack unpair failed: SDK could not be started");
      return false;
    }
  }

  const splayer_auth_status_t status = authApi->get_auth_status(splayer);
  if (status == SPLAYER_AUTH_STATUS_NOT_PAIRED)
  {
    finishUnpair();
    return false;
  }
  if (unpairState == UnpairState::WaitingForAuthStatus && status != SPLAYER_AUTH_STATUS_UNKNOWN)
  {
    authApi->unpair(splayer);
    unpairState = UnpairState::Unpairing;
  }

  if (std::chrono::steady_clock::now() >= unpairDeadline)
  {
    unpairState = UnpairState::Idle;
    lastErrorPtr->set("Soundtrack unpair did not complete");
    return false;
  }
  return true;
}

// Publishes the unpaired state right away; while disabled, syncSensorState() does not run (no SDK) to do it.
void Soundtrack::finishUnpair()
{
  unpairState = UnpairState::Idle;
  authStatusPtr->set(authStatusToString(SPLAYER_AUTH_STATUS_NOT_PAIRED));
  pairedPtr->set(false);
  lastPairedPtr->set(false);
  soundzonePtr->set(json::object());
  libraryPtr->set(json::array());
  currentSourcePtr->set(json::object());
  lastErrorPtr->set("");
}

// While disabled: at nextStatusCheck, starts the SDK (paused) until it reports the auth status, publishes paired /
// authStatus / lastPaired, and schedules the next check. Returns true while the check still needs the SDK.
bool Soundtrack::stepStatusCheck(std::chrono::steady_clock::time_point now)
{
  if (!statusCheckRunning)
  {
    if (nextStatusCheck == std::chrono::steady_clock::time_point{} || now < nextStatusCheck)
    {
      return false;
    }
    statusCheckRunning = true;
    statusCheckDeadline = now + STATUS_CHECK_TIMEOUT;
  }

  if (!sdkInitialized || splayer == nullptr)
  {
    if (!initializeSdk(true))
    {
      statusCheckRunning = false;
      nextStatusCheck = now + STATUS_CHECK_INTERVAL;
      return false;
    }
  }

  const int status = static_cast<int>(authApi->get_auth_status(splayer));
  if (status == SPLAYER_AUTH_STATUS_UNKNOWN && now < statusCheckDeadline)
  {
    return true;
  }
  // after the timeout the status stays as it was (unknown when never known)
  if (status != SPLAYER_AUTH_STATUS_UNKNOWN)
  {
    authStatusPtr->set(authStatusToString(status));
    pairedPtr->set(status == SPLAYER_AUTH_STATUS_PAIRED);
    if (status == SPLAYER_AUTH_STATUS_PAIRED)
    {
      lastPairedPtr->set(true);
    }
    else if (status == SPLAYER_AUTH_STATUS_NOT_PAIRED)
    {
      lastPairedPtr->set(false);
      soundzonePtr->set(json::object());
    }
  }
  statusCheckRunning = false;
  nextStatusCheck = now + STATUS_CHECK_INTERVAL;
  return false;
}

void Soundtrack::syncTroubles()
{
  splayer_troubles_array_t *arr = nullptr;
  const int rc = troublesApi->get_troubles(splayer, &arr);
  if (rc != 0 || arr == nullptr)
  {
    return;
  }

  json out = json::array();
  for (size_t i = 0; i < arr->size; ++i)
  {
    const splayer_trouble_t &t = arr->splayer_trouble_array[i];
    json row = json::object();
    row["name"] = t.trouble_name == nullptr ? "" : t.trouble_name;
    row["comment"] = t.trouble_comment == nullptr ? "" : t.trouble_comment;
    row["performed"] = t.trouble_test_performed != 0;
    row["ok"] = t.trouble_test_value != 0;
    row["severity"] = static_cast<int>(t.trouble_severity);
    out.push_back(row);
  }
  troublesApi->free_troubles(arr);
  troublesPtr->set(out);
}

void Soundtrack::syncMetadata()
{
  splayer_track_metadata_t *md = metadataApi->get_current_track_metadata(splayer);
  if (md == nullptr)
  {
    return;
  }

  json artists = json::array();
  for (int i = 0; i < md->num_artists; ++i)
  {
    artists.push_back(md->artists[i] == nullptr ? "" : md->artists[i]);
  }

  json out = json::object();
  out["title"] = md->track_title == nullptr ? "" : md->track_title;
  out["album"] = md->album_name == nullptr ? "" : md->album_name;
  out["artists"] = artists;
  out["isrc"] = md->isrc == nullptr ? "" : md->isrc;
  out["durationMs"] = md->duration_ms;
  out["positionSec"] = metadataApi->get_current_track_position(splayer);
  out["albumArtUri"] = md->album_image_uri == nullptr ? "" : md->album_image_uri;
  out["albumArtCached"] = md->is_album_image_cached;

  currentTrackPtr->set(out);
  metadataApi->free_track_metadata(md);

  trackTitlePtr->set(out["title"].get<string>());
  trackAlbumPtr->set(out["album"].get<string>());
  string artistLine;
  for (const auto &a : artists)
  {
    if (!artistLine.empty())
    {
      artistLine += ", ";
    }
    artistLine += a.get<string>();
  }
  trackArtistPtr->set(artistLine);

  const int64_t durationMs = out["durationMs"].get<int64_t>();
  const int64_t positionSec = out["positionSec"].get<int64_t>();
  trackDurationPtr->set(static_cast<uint32_t>(durationMs > 0 ? durationMs / 1000 : 0));
  trackPositionPtr->set(static_cast<uint32_t>(positionSec > 0 ? positionSec : 0));
  const string key = out["title"].get<string>() + '\n' + artistLine + '\n' + out["album"].get<string>() + '\n' + out["isrc"].get<string>();
  if (key != trackKey)
  {
    trackKey = key;
    trackPositionSec = positionSec;
    trackStartedAt = std::chrono::steady_clock::now();
    trackPositionMovedAt = {};
  }
  else if (positionSec != trackPositionSec)
  {
    trackPositionSec = positionSec;
    trackPositionMovedAt = std::chrono::steady_clock::now();
  }
  const string uri = out["albumArtUri"].get<string>();
  if (uri != albumArtUri)
  {
    // a different album art: drop the old one right away, fetch the new one below
    albumArtUri = uri;
    albumArtPending = !uri.empty();
    albumArtAttempts = 0;
    lastAlbumArtAttempt = {};
    AlbumArtFiles::remove(albumArtFile);
    albumArtFile.clear();
    trackAlbumArtPtr->set("");
    trackAlbumArtUrlPtr->set("");
  }
  syncAlbumArt();
}

// Downloads the album art of the current track from the URI the SDK reports and publishes it as a file. The SDK's own
// image cache (get_current_track_album_image) is not used: is_album_image_cached never became true. The download runs on a
// worker thread, so the update thread is never blocked by the network.
void Soundtrack::syncAlbumArt()
{
  if (albumArtDownload.valid())
  {
    if (albumArtDownload.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    {
      return;
    }
    const string file = albumArtDownload.get();
    if (!file.empty() && albumArtPending && albumArtDownloadUri == albumArtUri)
    {
      albumArtPending = false;
      albumArtFile = file;
      trackAlbumArtPtr->set(file);
      trackAlbumArtUrlPtr->set(albumArtDownloadUri);
    }
    else
    {
      AlbumArtFiles::remove(file); // the track changed (or the source was deselected) while it was downloading
    }
  }

  const auto now = std::chrono::steady_clock::now();
  if (!albumArtPending || albumArtAttempts >= 5 || now - lastAlbumArtAttempt < std::chrono::seconds(3))
  {
    return;
  }
  lastAlbumArtAttempt = now;
  ++albumArtAttempts;
  albumArtDownloadUri = albumArtUri;
  albumArtDownload = std::async(std::launch::async, [uri = albumArtUri]() { return AlbumArtFiles::download("soundtrack", uri); });
}

// Empties the track elements and removes the album art, for when Soundtrack is not the selected audio source
void Soundtrack::clearTrack()
{
  trackTitlePtr->set("");
  trackArtistPtr->set("");
  trackAlbumPtr->set("");
  trackDurationPtr->set(0);
  trackPositionPtr->set(0);
  trackAlbumArtPtr->set("");
  trackAlbumArtUrlPtr->set("");
  currentTrackPtr->set(json::object());
  AlbumArtFiles::remove(albumArtFile);
  albumArtFile.clear();
  albumArtUri.clear();
  albumArtPending = false;
  trackKey.clear();
  trackPositionSec = -1;
  trackStartedAt = {};
  trackPositionMovedAt = {};
}

void Soundtrack::handleControls()
{
  if (pairPtr->isModified() && pairPtr->get())
  {
    const string code = pairCodePtr->get();
    if (!code.empty())
    {
      const int rc = authApi->initiate_pair_with_code(splayer, code.c_str());
      if (rc != 0)
      {
        lastErrorPtr->set("Soundtrack pair initiation failed");
      }
      else
      {
        pairingRequested = true;
      }
    }
    pairPtr->set(false);
  }

  if (unpairPtr->isModified() && unpairPtr->get())
  {
    requestUnpair();
    unpairPtr->set(false);
    stepUnpair();
  }

  const bool playModified = playPtr->isModified();
  const bool wantsPlay = playPtr->get();
  const bool isPlayingNow = controlsApi->is_playing(splayer) != 0;
  const bool shouldForcePause = !wantsPlay && isPlayingNow;
  if (playModified || shouldForcePause)
  {
    const int rc = wantsPlay ? controlsApi->play(splayer) : controlsApi->pause(splayer);
    if (rc != 0)
    {
      lastErrorPtr->set(wantsPlay ? "Soundtrack play failed" : "Soundtrack pause failed");
    }
    else
    {
      restorePlayStatePending = false;
      if (playModified)
      {
        startPendingCommand(wantsPlay ? PendingCommand::Play : PendingCommand::Pause);
      }
    }
  }

  if (nextPtr->isModified() && nextPtr->get())
  {
    if (controlsApi->skip_tracks(splayer, 1) != 0)
    {
      lastErrorPtr->set("Soundtrack next failed");
    }
    else
    {
      startPendingCommand(PendingCommand::Track);
    }
    nextPtr->set(false);
  }

  if (volumePtr->isModified() || mutePtr->isModified())
  {
    const uint32_t requestedVolume = volumePtr->get();
    const uint32_t effectiveVolume = mutePtr->get() ? 0U : requestedVolume;
    if (controlsApi->set_volume(splayer, static_cast<int>(effectiveVolume)) != 0)
    {
      lastErrorPtr->set("Soundtrack volume set failed");
    }
  }

  if (isModified({playFromSourceIdPtr, playFromSourceTypePtr, playFromNowPtr}))
  {
    const string sourceId = playFromSourceIdPtr->get();
    if (!sourceId.empty())
    {
      const int sourceType = playFromSourceTypePtr->getEnumValue();
      const char *sourceTypeName = sourceTypeToString(sourceType);

      // If the library has been fetched, validate that sourceId matches the selected source type.
      // This catches a common integration mistake: sending a playlist ID while selecting schedule.
      bool sourceFoundInLibrary = false;
      bool sourceTypeMatches = false;
      for (const auto &entry : libraryAccumulated)
      {
        if (!entry.is_object())
        {
          continue;
        }
        const string id = entry.value("id", "");
        if (id != sourceId)
        {
          continue;
        }
        sourceFoundInLibrary = true;
        sourceTypeMatches = entry.value("type", "") == sourceTypeName;
        break;
      }

      if (sourceFoundInLibrary && !sourceTypeMatches)
      {
        lastErrorPtr->set("Soundtrack set_play_from rejected: sourceId type does not match playFromSourceType");
        return;
      }

      const int playNow = playFromNowPtr->get() ? 1 : 0;
      const int rc = libraryApi->set_play_from(splayer, sourceId.c_str(), static_cast<splayer_source_type_t>(sourceType), playNow);
      if (rc != 0)
      {
        lastErrorPtr->set("Soundtrack set_play_from failed (check sourceId and playFromSourceType)");
      }
      else
      {
        lastErrorPtr->set("");
        if (playNow)
        {
          startPendingCommand(PendingCommand::Track);
        }
      }
    }
    // an empty playFromSourceId selects nothing (it is also what the elements' initial modified flag reports)
  }
}

const char *Soundtrack::authStatusToString(int status) const
{
  switch (status)
  {
    case SPLAYER_AUTH_STATUS_PAIRED: return "paired";
    case SPLAYER_AUTH_STATUS_NOT_PAIRED: return "not_paired";
    case SPLAYER_AUTH_STATUS_UPDATE_REQUIRED: return "update_required";
    case SPLAYER_AUTH_STATUS_UNKNOWN:
    default:
      return "unknown";
  }
}

const char *Soundtrack::sourceTypeToString(int type) const
{
  auto it = sourceTypeMap.find(type);
  if (it == sourceTypeMap.end())
  {
    return "playlist";
  }
  return it->second;
}

int Soundtrack::sourceTypeFromString(const string &type) const
{
  if (type == "schedule")
  {
    return 1;
  }
  return 0;
}

#else // SOUNDTRACK_ENABLED

Soundtrack::Soundtrack(string path, Object *parent)
  : LeafObject(path, parent)
{
  assert(false && "Soundtrack SDK unsupported on this architecture");
}

#endif // SOUNDTRACK_ENABLED
