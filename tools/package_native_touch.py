#!/usr/bin/env python3
"""Bundle the guest helpers: ad-hoc signed, claiming no entitlements.

The touch companion publishes Henge's emulated USB touchscreen, so it needs no
virtual-HID entitlement and no provisioning profile. Both bundles are signed
ad-hoc with empty entitlements, and the packager verifies that claim before
writing the archive, so a stripped or restricted claim fails the build rather
than quietly shipping.
"""
import argparse
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import tarfile
import tempfile


def run(*args):
    return subprocess.run(args, check=True, capture_output=True).stdout


def sign(bundle, identity='-'):
    empty = bundle.parent / '.henge-empty-entitlements.plist'
    empty.write_bytes(plistlib.dumps({}))
    try:
        run('codesign', '--force', '--sign', identity, '--entitlements', str(empty), str(bundle))
    finally:
        empty.unlink(missing_ok=True)
    run('codesign', '--verify', '--strict', str(bundle))
    claimed = plistlib.loads(run('codesign', '-d', '--entitlements', '-', '--xml', str(bundle)))
    if claimed != {}:
        raise ValueError(f'{bundle.name} claims entitlements {claimed!r}; the guest helpers must claim none')


def package(args):
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='henge-touch-package-', dir=args.output.parent) as temporary:
        root = Path(temporary)
        app = root / 'Henge Touch Agent.app'
        contents = app / 'Contents'
        executable = contents / 'MacOS' / 'henge-touch-agent'
        executable.parent.mkdir(parents=True)
        shutil.copy2(args.binary, executable)
        executable.chmod(0o755)
        (contents / 'Info.plist').write_bytes(plistlib.dumps({
            'CFBundleIdentifier': args.bundle_id,
            'CFBundleExecutable': executable.name,
            'CFBundleName': 'Henge Touch Agent',
            'CFBundlePackageType': 'APPL',
            'CFBundleVersion': '1',
            'CFBundleShortVersionString': '1.0',
            'LSMinimumSystemVersion': '15.0',
            'LSUIElement': True,
            'NSLocalNetworkUsageDescription': 'Connect to Henge on your device for touch input.',
            'NSHumanReadableCopyright': 'Henge contributors',
        }))
        sign(app)

        sharing_app = None
        if args.sharing_binary:
            sharing_app = root / 'Henge Sharing Agent.app'
            sharing_contents = sharing_app / 'Contents'
            sharing_executable = sharing_contents / 'MacOS' / 'henge-agent'
            sharing_executable.parent.mkdir(parents=True)
            shutil.copy2(args.sharing_binary, sharing_executable)
            sharing_executable.chmod(0o755)
            (sharing_contents / 'Info.plist').write_bytes(plistlib.dumps({
                'CFBundleIdentifier': 'dev.henge.sharing-agent',
                'CFBundleExecutable': sharing_executable.name,
                'CFBundleName': 'Henge Sharing Agent',
                'CFBundlePackageType': 'APPL',
                'CFBundleInfoDictionaryVersion': '6.0',
                'CFBundleVersion': '1',
                'CFBundleShortVersionString': '1.0',
                'LSMinimumSystemVersion': '12.0',
                'LSUIElement': True,
                'NSLocalNetworkUsageDescription': 'Connect to Henge on your device for the shared folder, clipboard and touch input.',
            }))
            sign(sharing_app)

            # Henge Input: the same binary, run from an input method bundle. macOS tells an
            # input method when a text field takes the text, which is the one way to know it
            # without Accessibility permission; it passes every key on untouched.
            # macOS lists a third-party input method only when its bundle id contains
            # "inputmethod" (the picker filters the rest out before reading Info.plist), and
            # imklaunchagent requires the connection name to be "<bundle id>_Connection".
            # macOS 26 also refuses to start a method that lacks the delegate, data source and
            # session controller keys, so all four point at the controller. And an input method
            # is a UI element app, not a background-only one: LSUIElement, never
            # LSBackgroundOnly, as every input method that works on macOS 26 is — IMK does not
            # start the controller of a background-only bundle (WindInput, Squirrel, vChewing).
            input_app = root / 'Henge Input.app'
            input_contents = input_app / 'Contents'
            input_executable = input_contents / 'MacOS' / 'henge-input'
            input_executable.parent.mkdir(parents=True)
            shutil.copy2(args.sharing_binary, input_executable)
            input_executable.chmod(0o755)
            (input_contents / 'Info.plist').write_bytes(plistlib.dumps({
                'CFBundleIdentifier': 'dev.henge.inputmethod',
                'CFBundleExecutable': input_executable.name,
                'CFBundleName': 'Henge Input',
                'CFBundleDisplayName': 'Henge Input',
                'CFBundlePackageType': 'APPL',
                'CFBundleInfoDictionaryVersion': '6.0',
                'CFBundleDevelopmentRegion': 'en',
                'CFBundleVersion': '1',
                'CFBundleShortVersionString': '1.0',
                'LSMinimumSystemVersion': '12.0',
                'LSUIElement': True,
                'NSPrincipalClass': 'NSApplication',
                'InputMethodType': 'Keyboard',
                'InputMethodConnectionName': 'dev.henge.inputmethod_Connection',
                'InputMethodServerControllerClass': 'HengeInputController',
                'InputMethodServerDelegateClass': 'HengeInputController',
                'InputMethodServerDataSourceClass': 'HengeInputController',
                'InputMethodSessionController': 'HengeInputController',
                'TISInputSourceID': 'dev.henge.inputmethod',
                'TISIntendedLanguage': 'en',
                'tsInputMethodCharacterRepertoireKey': ['Latn'],
                'ComponentInputModeDict': {
                    'tsInputModeListKey': {
                        'dev.henge.inputmethod.Latin': {
                            'TISInputSourceID': 'dev.henge.inputmethod.Latin',
                            'TISIntendedLanguage': 'en',
                            'tsInputModeCharacterRepertoireKey': ['Latn'],
                            'tsInputModeDefaultStateKey': True,
                            'tsInputModeIsVisibleKey': True,
                            'tsInputModePrimaryInScriptKey': True,
                            'tsInputModeScriptKey': 'smUnicodeScript',
                        },
                    },
                    'tsVisibleInputModeOrderedArrayKey': ['dev.henge.inputmethod.Latin'],
                },
                'NSHumanReadableCopyright': 'Henge contributors',
            }))
            sign(input_app)

        archive = root / 'helper.tar.gz'
        with tarfile.open(archive, 'w:gz') as tar:
            tar.add(app, arcname=app.name)
            if sharing_app:
                tar.add(sharing_app, arcname=sharing_app.name)
                tar.add(input_app, arcname=input_app.name)
        os.replace(archive, args.output)
    print(f'{args.output}: USB touch; no entitlements claimed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--sharing-binary', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--bundle-id', default=os.getenv('HENGE_TOUCH_BUNDLE_ID', 'dev.henge.touch-agent'))
    args = parser.parse_args()
    try:
        package(args)
    except (ValueError, subprocess.CalledProcessError) as error:
        detail = error.stderr.decode(errors='replace') if isinstance(error, subprocess.CalledProcessError) and error.stderr else str(error)
        parser.exit(1, f'Native touch packaging failed: {detail}\n')


if __name__ == '__main__':
    main()
