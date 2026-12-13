#!/usr/bin/env python3
"""The guest helpers claim no entitlements: the touch companion publishes
Henge's emulated USB touchscreen, so no signing variable or provisioning
profile is needed, and any entitlement appearing in the signed bundle fails
packaging. The source must not import CoreHID or publish a virtual device."""
import importlib.util
from pathlib import Path
import re
import unittest
import sys
sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('packaging', ROOT / 'tools/package_native_touch.py')
packaging = importlib.util.module_from_spec(spec)
spec.loader.exec_module(packaging)


class PackagingTests(unittest.TestCase):
    def test_no_provisioning_surface(self):
        # The entitlement machinery is gone: no profile variables, no
        # entitlement constants, nothing to sign with but the default.
        self.assertFalse(hasattr(packaging, 'profile_entitlements'))
        self.assertFalse(hasattr(packaging, 'HID'))
        source = (ROOT / 'tools/package_native_touch.py').read_text(encoding='utf-8')
        for gone in ('HENGE_TOUCH_PROFILE', 'HENGE_TOUCH_IDENTITY', 'HENGE_TOUCH_DEVELOPMENT',
                     'hid.virtual.device', 'profile_entitlements'):
            self.assertNotIn(gone, source)

    def test_no_corehid_in_companion_sources(self):
        sources = [ROOT / 'tools/henge-touch-agent.swift'] + sorted((ROOT / 'tools/native-touch').glob('*.swift'))
        self.assertTrue(sources)
        for path in sources:
            text = path.read_text(encoding='utf-8')
            self.assertNotIn('CoreHID', text, path)
            self.assertNotIn('HIDVirtualDevice', text, path)

    def test_signing_claims_no_entitlements(self):
        # sign() verifies the claimed entitlements are empty; the check is
        # against the empty dictionary it signs with.
        source = (ROOT / 'tools/package_native_touch.py').read_text(encoding='utf-8')
        self.assertRegex(source, r'plistlib\.dumps\(\{\}\)')
        self.assertRegex(source, r'claimed != \{\}')


if __name__ == '__main__':
    unittest.main()
