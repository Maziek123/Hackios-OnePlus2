#!/usr/bin/env python3
"""
op2netprefs.py IN OUT: add a Wi-Fi network service for wl0 to iOS's preferences.plist (2026-12-15).

iOS makes its first network set ("Automatic") when configd knows all interfaces, early in the start. Our wl0 appears about
two minutes later, so no set was ever made, and wifid, which only adds its service to existing sets, added nothing: no
address for apps. This writes what iOS itself writes on an iPhone, with wl0 for en0: DHCP, automatic IPv6.
File on the phone: /private/var/preferences/SystemConfiguration/preferences.plist (put it back with op2hfsw.py rewrite).
"""
import plistlib
import sys
import uuid

p = plistlib.load(open(sys.argv[1], 'rb'))
if p.get('Sets') or p.get('NetworkServices') or p.get('CurrentSet'):
    sys.exit('op2netprefs: the file has network sets or services already: nothing done')
sv, st = str(uuid.uuid4()).upper(), str(uuid.uuid4()).upper()
p['NetworkServices'] = {sv: {
    'DNS': {}, 'IPv4': {'ConfigMethod': 'DHCP'}, 'IPv6': {'ConfigMethod': 'Automatic'},
    'Interface': {'DeviceName': 'wl0', 'Hardware': 'AirPort', 'Type': 'Ethernet', 'UserDefinedName': 'Wi-Fi'},
    'Proxies': {'ExceptionsList': ['*.local', '169.254/16'], 'FTPPassive': 1}, 'UserDefinedName': 'Wi-Fi'}}
p['Sets'] = {st: {'UserDefinedName': 'Automatic', 'Network': {
    'Global': {'IPv4': {'ServiceOrder': [sv]}}, 'Interface': {},
    'Service': {sv: {'__LINK__': '/NetworkServices/' + sv}}}}}
p['CurrentSet'] = '/Sets/' + st
data = plistlib.dumps(p, fmt=plistlib.FMT_BINARY)
open(sys.argv[2], 'wb').write(data)
print('op2netprefs: %d bytes' % len(data))
