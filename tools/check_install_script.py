#!/usr/bin/env python3
"""Pull install_script out of host/share.c and check that it is a valid shell script
whose heredocs produce a valid helper runner and a valid LaunchAgent plist."""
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
open('/tmp/install.sh', 'w', encoding='utf-8').write(text)

home = '/Users/test'
d = home + '/Library/Application Support/Henge'
w = d + '/start-helper.sh'
runner = text.split("cat > \"$W\" <<'SH'\n", 1)[1].split('\nSH\n', 1)[0]
open('/tmp/start-helper.sh', 'w', encoding='utf-8').write(runner)

plist = text.split('cat > "$P" <<EOF\n', 1)[1].split('\nEOF\n', 2)[0]
plist = plist.replace('$W', w)
loaded = plistlib.loads(plist.encode())

print('install.sh bytes:', len(text))
print('wrapper first/last:', runner.splitlines()[0], '|', runner.splitlines()[-1])
print('plist Label:', loaded['Label'])
print('plist ProgramArguments:', loaded['ProgramArguments'])
assert loaded['ProgramArguments'] == ['/bin/sh', w]
assert loaded['KeepAlive'] is True and loaded['RunAtLoad'] is True
assert loaded['LimitLoadToSessionType'] == 'Aqua'
assert 'Henge Sharing Agent.app' in runner and 'pgrep -x Dock' in runner
print('ok')
