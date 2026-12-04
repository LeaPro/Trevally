# Custom Channels Auth and Playback
  Email: customchannels@leaprofessional.com
  Password: 1Uv!wN1AA8Bm
## 1. Configure Runtime Credentials
1. Set `CUSTOMCHANNELS_API_URL` (for example `https://pro.customchannels.net`).
2. Set `CUSTOMCHANNELS_DEVELOPER_KEY`.
3. Or export environment variables before starting `application-server`:

```sh
export CUSTOMCHANNELS_DEVELOPER_KEY="<your-developer-key>"
export CUSTOMCHANNELS_PLAYER_CMD='ffmpeg -nostdin -loglevel warning -rw_timeout 15000000 -i "%URL%" -f wav - 2>/tmp/customchannels-ffmpeg.log | aplay -D net_audio 2>/tmp/customchannels-aplay.log'
./application-server
4. OR just use the defaults coded in CustomChannels.cpp
```

## 2. Register Listener
1. Set `redirectUrl` and optional `successUrl`.
2. Trigger `registerListener=true`.
3. Expected result:
   1. `status=awaiting_user_authorization`
   2. `authUrl` populated

## 3. User Authorization
1. Open `authUrl` in a browser.
2. Sign in and authorize the account.
3. Capture `auth_code` from the redirect callback or query parameters.

## 4. Exchange Auth Code For Tokens
1. Set `authCode`.
2. Trigger `exchangeAuthCode=true`.
3. Expected result:
   1. `status=authenticated`
   2. `access_token` stored internally
   3. `refresh_token` stored internally
   4. `accessExpiresAt` and `refreshExpiresAt` populated

## 5. Fetch Channels
1. Trigger `fetchChannels=true` (also done automatically after sign-in and enable, and every 15 minutes).
2. Expected result:
   1. `channels` JSON sensor populated with channel list
3. `libraryState` tells an empty `channels` from one still being fetched: `loading` until it has been fetched after
   enable / sign-in (`loaded`, even when empty; later refetches do not change it); `error` when the fetch failed (it
   is retried after 30 s); `unavailable` while `enable=false` or not signed in.

## 6. Select And Play
1. Set `channelId` from `channels`.
2. Optionally set `format` (for example `mp3`) and `zone`.
3. Set `play=true`.
4. Expected result:
   1. `nowPlaying` JSON populated (`url`, `type`, `metadata`)
   2. Local player process starts with returned URL
   3. `isPlaying=true`
5. `playbackState` is what a UI should show:
   1. `loading` while `play=true` and the stream's audio is not output yet (also from `next` until the new stream
      plays, and between tracks)
   2. `playing` while the audio is output
   3. `stopped` otherwise: `play=false`, `enable=false`, no `channelId`, or the provider unreachable
      (`websiteReachable=false`; playback resumes by itself when it is back)
   4. `loading` ends after at most 15 s with `stopped`, and `lastError` is set (unless it already holds an error).
      Custom Channels has no pause.

## 7. Next Track or Message
1. Trigger `next=true`.
2. Expected result:
   1. New `nowPlaying` payload
   2. Playback restarts with a new URL

## 8. Stop Playback
1. Trigger `stop=true`.
2. Expected result:
   1. Player process terminated
   2. `isPlaying=false`

## 9. Refresh Token
1. While enabled, the object refreshes the tokens itself: 5 minutes before `accessExpiresAt` (every 20 minutes when
   that is unknown), at enable/startup, and right away when a request is answered "Expired access token". Access tokens
   last 24 hours, refresh tokens 7 days; every refresh returns a new pair (so the sign-in lasts as long as the panel is
   enabled and online at least once a week) and revokes the old access token. A request that was sent with a token a
   refresh has replaced since is sent again with the new one, without an error.
2. Trigger `refreshAccess=true` to refresh now.
3. Expected result:
   1. New access and refresh token pair stored
   2. Expiry timestamps updated
   3. `status` remains `authenticated`
4. When the server rejects the refresh token (expired, `refreshExpiresAt` passed, or revoked): tokens, `channels` and
   `nowPlaying` cleared, playback stopped, `status=auth_required`, `lastError` = the server's message (e.g.
   `Expired refresh_token. User must reauthorize`). The user must sign in again (steps 2-4); `channelId` is kept.

## 10. Unpair (Forget The Account)
1. Trigger `unpair=true`. Works whether `enable` is true or false.
2. Expected result:
   1. Playback stopped, `play=false`, `isPlaying=false`
   2. `accessToken`, `refreshToken`, `accessExpiresAt`, `refreshExpiresAt` empty
   3. `channels`, `channelId`, `nowPlaying` and `authUrl` cleared
   4. `status=not_configured` (pair again with steps 2-4)
3. Prefer this over writing empty tokens: clearing `accessToken` while `refreshToken` is still set makes the object
   fetch a new access token, and a token refresh already in flight would write the tokens back. `unpair` cancels both.
4. Use `status` to tell whether an account is set up, not the tokens: they are empty for `auth_required` too.

## 11. Status
1. `not_configured` - no account; sign in with steps 2-4.
2. `awaiting_user_authorization` - signing in, waiting for step 3.
3. `authenticated` - signed in. Temporary problems (provider unreachable, failed requests) do not change it; see
   `websiteReachable` and `lastError`.
4. `auth_required` - sign-in failed or expired; the user must sign in again. Also set from the device clock when
   `refreshExpiresAt` has passed (at startup and while disabled); the tokens are only cleared once the server confirms
   it when enabled. After the server rejects the sign-in, the persisted `reauthRequired=true` keeps `status` at
   `auth_required` across restarts (instead of `not_configured`) until signing in again or `unpair`.
5. `firmware_error` - the firmware has no developer key (not a user problem; `lastError` says so).

## 12. Error Handling
1. Any API failure sets `lastError`. The server answers failures with HTTP 200 and
   `{"status":"failed","message":...}`; the message is shown in `lastError`.
2. Common causes:
   1. Unauthorized or expired auth code
   2. Expired refresh token (`status=auth_required`, see 9.4)
   3. Expired access token (renewed automatically, see 9.1)
   4. Invalid developer key
   5. Cancelled account
3. Recovery:
   1. If refresh fails due to expiry, rerun register -> authorize -> exchange flow.
   2. A failed channels fetch is retried automatically after 30 seconds.

## Operational Notes
1. `awaiting_user_authorization` after register is expected and indicates step 3 is pending.
2. Track and message URLs can expire quickly; `next` or re-`play` fetches a fresh URL.
3. Do not store real developer keys or tokens in source comments committed to git.
