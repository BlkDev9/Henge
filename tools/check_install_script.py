#!/usr/bin/env python3
"""Pull install_script out of host/share.c and check that it is a valid shell script
that installs Guest Tools as an app login item: the bundle in ~/Applications registers
itself with ServiceManagement (--login-item-enable), and no LaunchAgent of its own is
written."""
import os
import re

src = open('host/share.c', encoding='utf-8').read()
start = src.index('static const char install_script[] =')
end = src.index("You can close this window.", start)
body = src[start:end]

# Drop C comments, keep the concatenated string literals, resolve HV_SHARE_ADDR.
body = re.sub(r'/\*.*?\*/', '', body, flags=re.S)
parts = re.findall(r'"((?:[^"\\]|\\.)*)"', body)
text = ''.join(p.encode().decode('unicode_escape') for p in parts)
text = text.replace('HV_SHARE_ADDR', '10.0.2.4')
# The macro sits between two literals, so the join leaves a bare '/': put the address back.
text = text.replace('http:///.henge', 'http://10.0.2.4/.henge')
assert 'curl -fsS http://10.0.2.4/.henge/agent' in text
assert 'curl -fsS http://10.0.2.4/.henge/touch-agent' in text
os.makedirs('build', exist_ok=True)
open('build/install.sh', 'w', encoding='utf-8').write(text)

print('install.sh bytes:', len(text))

# Guest Tools is an app that opens at login, and it is its own login item: the bundle is
# installed in ~/Applications (a place macOS knows as an app, and where an ad-hoc signed
# main app registers with SMAppService), and the app's own binary registers it with
# ServiceManagement (--login-item-enable). System Settings lists it under Open at Login as
# Henge Sharing Agent. The LaunchAgent it used to be ran it as a background item, listed in
# App Background Activity as an item from an unidentified developer.
assert 'D="$HOME/Library/Application Support/Henge"' in text
assert 'mkdir -p "$D" "$HOME/Applications" "$HOME/Library/LaunchAgents"' in text
assert 'APP="$HOME/Applications/Henge Sharing Agent.app"' in text
assert 'mv "$T/Henge Sharing Agent.app" "$HOME/Applications/Henge Sharing Agent.app"' in text
assert 'rm -rf "$HOME/Applications/Henge Sharing Agent.app" "$D/Henge Sharing Agent.app"' in text
assert 'lsregister -f "$APP"' in text, 'the helper bundle is not registered with LaunchServices'
assert '[ "$AG" = "$APP/Contents/MacOS/henge-agent" ]' in text
assert 'LI=$("$AG" --login-item-enable' in text, 'the app never registers itself as a login item'
assert "if [ \"$LI\" = 'enabled' ]" in text, 'the set up ignores an enabled login item'
assert "elif [ \"$LI\" = 'requires-approval' ]" in text, 'the set up never asks for approval'
assert 'Open at Login' in text and 'Henge Sharing Agent' in text
assert 'nohup "$AG"' in text, 'the helper is not started for this session'
# The old background job is taken out, not written: a LaunchAgent beside the login item
# would start a second helper at the next login and list it in App Background Activity.
assert 'launchctl bootout "gui/$(id -u)/com.henge.agent"' in text
assert 'rm -f "$P"' in text
assert '<key>Label</key><string>com.henge.agent</string>' not in text, 'the LaunchAgent is written again'
assert 'AssociatedBundleIdentifiers' not in text, 'the LaunchAgent plist is written again'
assert 'launchctl bootstrap "gui/$(id -u)" "$P"' not in text
assert 'launchctl kickstart "gui/$(id -u)/com.henge.agent"' not in text and 'launchctl print "gui/$(id -u)/com.henge.agent"' not in text
assert 'Background App Activity' not in text, 'the set up still calls the item a background item'
# The old wrapper is removed from a Mac that still has one, and nothing writes it again.
assert 'W="$D/start-helper.sh"' in text and 'rm -f "$W"' in text, 'the old wrapper is left behind'
assert 'cat > "$W"' not in text, 'the wrapper script is written again'
# Henge Input, the input method that opens the device's keyboard when a Mac text field takes the
# text: it goes where macOS reads input methods from, and it is selected there, or it never sees a
# text field. It must be the same binary, from the same archive. The installer clears the
# input-source caches and keeps Henge Input running from a LaunchAgent, because macOS 26/27 hide
# or refuse to start an ad-hoc signed input method unless a login agent publishes its service.
assert '"$HOME/Library/Input Methods"' in text
assert 'cp -R "$D/Henge Input.app" "$IM/Henge Input.app"' in text
assert 'henge-input" --enable' in text
assert 'mv "$T/Henge Input.app" "$D/Henge Input.app"' in text
assert 'dev.henge.inputmethod' in text
assert 'com.apple.IntlDataCache.le' in text
assert '<key>Label</key><string>dev.henge.inputmethod</string>' in text
assert 'launchctl bootstrap "gui/$(id -u)" "$IL"' in text
# Henge Helper, the menu bar app an earlier build installed, is taken out rather than written: the
# sharing helper has to be the only clipboard pump, and that app's login item would keep a second
# one alive. It must not get a plist of its own again.
assert 'launchctl bootout "gui/$(id -u)/com.henge.helper"' in text
assert 'rm -rf "$HOME/Applications/Henge Helper.app"' in text
assert '<key>Label</key><string>com.henge.helper</string>' not in text, 'the menu bar app is installed again'
assert 'exit 0' not in text[:text.index('/.henge/agent')], 'the script stops before installing the helper'
print('ok')
