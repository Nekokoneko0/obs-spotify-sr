# OBS Plugin Spotify song request


## Quick Start

To get started copy obs-spotify-sr.dll to \obs-studio\obs-plugins\64bit
 (Download link if you can't find it: https://github.com/Nekokoneko0/obs-spotify-sr/releases/download/obs-plugin/obs-spotify-sr.dll)

When you open plugin settings you will see settings to fill up.

Please fill your twitch channel name and proceed with rest:
- On site https://twitchinsights.net/checkuser when you type your twitch channel name you will get ID konta bota
- You will need to create app in https://dev.twitch.tv/console/apps/
- There you will get twitch Client ID and Client Secret (please add redirect URL on twitch page to refresh tokens)

Next on Spotify page you must fill new boxes:
- Go to site https://developer.spotify.com/dashboard/ and crate new app
- There fill Redirect URL that's visible on Spotiffy settings in plugin
- Next you will get Client ID and Client Secret so copy that and paste in plugin

When everything is filled up click zapisz and uruchom bota (if you need to start plugin with obs check "uruchamiaj bota automatycznie...)
If the status is green and you can see "Status: Aktywny i połączony z czatem" everything is working <3

## commends

Chatters can only use commend sr and queue, but moderators and you have acces to the rest commends:

* `!sr <link>`: To add song from Spotify to queue.
* `!queue`: Bot will write full queue and time to end.
* `!skip`: To Skip song.
* `!pause`: To pause queue.
* `!play`: To reasume queue after pause.
* `!prev`: To go back with recent song.
* `!stop`: To clear all of the songs from queue.
