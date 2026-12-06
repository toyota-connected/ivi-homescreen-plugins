# Security policy

## Reporting a vulnerability

Report it privately through GitHub:
[Security > Report a vulnerability](https://github.com/toyota-connected/ivi-homescreen-plugins/security/advisories/new).
Don't open a public issue or discuss it on Discord until a fix is out.

Include the plugin, the version or commit, the ivi-homescreen backend and
build options, and the steps or input that trigger it.

## Scope

In scope is code in this repository, in particular the parts that take input
from outside the process:

- platform channel message decoding in each plugin
- stored secrets (`secure_storage`) and sign-in tokens (`google_sign_in`)
- HTTP responses (`plugin_common_curl`)
- camera, video and other media from devices and files
- URLs and file paths handed to `url_launcher`, `file_selector` and
  `webview_flutter_view`
- the CI workflows and the `homescreen-build` action

ivi-homescreen itself has its own
[policy](https://github.com/toyota-connected/ivi-homescreen/blob/v3.0/SECURITY.md).
The Flutter engine, GStreamer, libcurl, CEF, PipeWire, libsecret and the other
libraries the plugins call belong to their own projects; report problems there.

## Supported versions

Fixes land on `v2.0`.  Older branches don't get security updates.
