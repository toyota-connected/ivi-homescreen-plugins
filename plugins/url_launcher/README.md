# URL Launcher

This plugin is used with the pub.dev package `url_launcher`
https://pub.dev/packages/url_launcher

## Functional Test Case

https://github.com/flutter/packages/tree/main/packages/url_launcher/url_launcher/example

## Allowed schemes

`canLaunchUrl` and `launchUrl` accept `http:`, `https:`, `ftp:`, `mailto:`
and `tel:`.  Anything else is rejected with `invalid_url` before `xdg-open`
runs.

`file:` is off by default: `xdg-open` would open any readable local file in
its default application.  Configure with `-DURL_LAUNCHER_ALLOW_FILE=ON` to
allow it.
