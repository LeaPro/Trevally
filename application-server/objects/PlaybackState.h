#pragma once

#include <chrono>

// playbackState / libraryState values, shared by the audio sources (bluetooth, soundtrack, customChannels)
enum class PlaybackState { Stopped, Loading, Playing, Paused };
enum class LibraryState { Unavailable, Loading, Loaded, Error };

inline const char *toString(PlaybackState s)
{
  switch (s)
  {
    case PlaybackState::Loading: return "loading";
    case PlaybackState::Playing: return "playing";
    case PlaybackState::Paused: return "paused";
    case PlaybackState::Stopped:
    default: return "stopped";
  }
}

inline const char *toString(LibraryState s)
{
  switch (s)
  {
    case LibraryState::Loading: return "loading";
    case LibraryState::Loaded: return "loaded";
    case LibraryState::Error: return "error";
    case LibraryState::Unavailable:
    default: return "unavailable";
  }
}

// Ends a loading playbackState that lasts too long: after LOADING_TIMEOUT the source reports what it actually does
// instead, until it leaves loading or restart() is called for a new command.
class LoadingTimeout
{
public:
  static constexpr std::chrono::seconds LOADING_TIMEOUT{15};

  // state: the state worked out by the source; actual: what to report once loading has timed out.
  // timedOut is set on the one call where the timeout is reached, for the source to report it.
  PlaybackState apply(PlaybackState state, PlaybackState actual, std::chrono::steady_clock::time_point now, bool &timedOut)
  {
    timedOut = false;
    if (state != PlaybackState::Loading)
    {
      restart();
      return state;
    }
    if (since == std::chrono::steady_clock::time_point{})
      since = now;
    if (!expired && now - since >= limit)
    {
      expired = true;
      timedOut = true;
    }
    return expired ? actual : state;
  }

  // A new command: loading may last timeout again (shorter for a command that is normally confirmed quickly)
  void restart(std::chrono::seconds timeout = LOADING_TIMEOUT)
  {
    since = {};
    expired = false;
    limit = timeout;
  }

private:
  std::chrono::steady_clock::time_point since{};
  bool expired = false;
  std::chrono::seconds limit = LOADING_TIMEOUT;
};
