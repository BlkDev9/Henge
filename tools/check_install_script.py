#!/usr/bin/env python3
"""Pull install_script out of host/share.c and check that it is a valid shell script
whose heredoc produces a valid LaunchAgent plist."""
import os
import plistlib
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

home = '/Users/test'
d = home + '/Library/Application Support/Henge'

# The script writes one plist: the sharing helper's, which runs the helper itself -- in its
# bundle when that verifies -- rather than a shell around it. A shell there is what put an item
# called "sh" in General > Login Items, so the shell wrapper must not come back.
at = text.index('<key>Label</key><string>com.henge.agent</string>')
plist = text[text.rindex('<?xml', 0, at):text.index('</plist>', at) + len('</plist>')]
program = plist.split('<key>ProgramArguments</key><array><string>', 1)[1].split('</string>', 1)[0]
plist = plist.replace('$PROG', d + '/Henge Sharing Agent.app/Contents/MacOS/henge-agent')
loaded = plistlib.loads(plist.encode())

print('install.sh bytes:', len(text))
print('login item program:', program)
print('plist Label:', loaded['Label'])
print('plist ProgramArguments:', loaded['ProgramArguments'])
print('plist AssociatedBundleIdentifiers:', loaded['AssociatedBundleIdentifiers'])
assert program == '$PROG', 'the login item does not run the helper it resolved'
assert loaded['ProgramArguments'] == [d + '/Henge Sharing Agent.app/Contents/MacOS/henge-agent']
assert loaded['KeepAlive'] == {'SuccessfulExit': False} and loaded['RunAtLoad'] is True
assert loaded['LimitLoadToSessionType'] == 'Aqua'
# macOS keeps the login item's approval against the app it belongs to: the job names the
# helper's bundle, and the set up registers that bundle with LaunchServices, or the item is
# a nameless background one that launchd never starts at login.
assert loaded['AssociatedBundleIdentifiers'] == ['dev.henge.sharing-agent'], loaded
assert 'lsregister -f "$APP"' in text, 'the helper bundle is not registered with LaunchServices'
assert 'APP="$D/Henge Sharing Agent.app"' in text
assert '/bin/sh' not in program, 'a shell wrapper is back in front of the helper'
# The old wrapper is removed from a Mac that still has one, and nothing writes it again.
assert 'W="$D/start-helper.sh"' in text and 'rm -f "$W"' in text, 'the old wrapper is left behind'
assert 'cat > "$W"' not in text, 'the wrapper script is written again'
# The set up says whether launchd owns the helper, which is what makes it start with the Mac.
assert 'ps -o ppid=' in text and 'login item' in text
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
