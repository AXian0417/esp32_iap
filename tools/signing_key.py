#!/usr/bin/env python
# SPDX-License-Identifier: MIT
"""Keep a project's app signing key: the plain key for the build, an encrypted copy for git.

    python <esp32_iap>/tools/signing_key.py init     new product: create the key and its copy
    python <esp32_iap>/tools/signing_key.py unlock   new machine or clone: decrypt the copy
    python <esp32_iap>/tools/signing_key.py passwd   change the password of the copy

Run it from the project directory (or pass -C DIR) in the IDF Python environment. The key path
comes from CONFIG_SECURE_BOOT_SIGNING_KEY (sdkconfig, else sdkconfig.defaults); the encrypted
copy is keys/<key file name>.enc, the name esp32_iap's build check looks for. The copy is in the
format of

    openssl enc -aes-256-cbc -pbkdf2 -iter 600000 -md sha256

so it can be decrypted by hand without this script (README, Signing).

A Python script in the IDF environment rather than an idf.py extension (not loaded in a fresh
clone, and not trusted for a registry component) or a shell script (not on Windows). It never
writes sdkconfig or sdkconfig.defaults: an sdkconfig that exists keeps its values, so a changed
default would silently not apply; it prints the settings to make instead.
"""

import argparse
import getpass
import hashlib
import os
import subprocess
import sys

from cryptography.exceptions import UnsupportedAlgorithm
from cryptography.hazmat.primitives import padding, serialization
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

ITERATIONS = 600000
MAGIC = b'Salted__'
MIN_PASSWORD = 8

SETTINGS = ('CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y\n'
            'CONFIG_SECURE_BOOT_SIGNING_KEY="keys.nosync/signing_key.pem"\n')


class Fail(Exception):
    pass


def read_config(path):
    values = {}
    try:
        with open(path, encoding='utf-8') as f:
            for line in f:
                line = line.strip()
                if line.startswith('CONFIG_') and '=' in line:
                    name, value = line.split('=', 1)
                    values[name] = value.strip('"')
    except FileNotFoundError:
        return None
    return values


def load_config(project):
    """The configuration the next build uses, and the file it was read from."""
    for name in ('sdkconfig', 'sdkconfig.defaults'):
        values = read_config(os.path.join(project, name))
        if values is not None:
            return values, name
    raise Fail('No sdkconfig or sdkconfig.defaults in %s: run this from the project directory '
               '(or pass -C DIR).' % project)


def key_paths(project, config):
    rel = config.get('CONFIG_SECURE_BOOT_SIGNING_KEY')
    key = os.path.normpath(os.path.join(project, rel))
    enc = os.path.join(project, 'keys', os.path.basename(key) + '.enc')
    return rel, key, enc


def derive(password, salt):
    d = hashlib.pbkdf2_hmac('sha256', password.encode('utf-8'), salt, ITERATIONS, 48)
    return d[:32], d[32:]


def encrypt(data, password):
    salt = os.urandom(8)
    key, iv = derive(password, salt)
    p = padding.PKCS7(128).padder()
    e = Cipher(algorithms.AES(key), modes.CBC(iv)).encryptor()
    return MAGIC + salt + e.update(p.update(data) + p.finalize()) + e.finalize()


def decrypt(blob, password):
    """The plain key, or Fail. A wrong password nearly always breaks the padding; the 1 in 256
    that does not is caught by parsing the result as a key."""
    if len(blob) < 32 or not blob.startswith(MAGIC) or (len(blob) - 16) % 16:
        raise Fail('Not an encrypted key file.')
    key, iv = derive(password, blob[8:16])
    d = Cipher(algorithms.AES(key), modes.CBC(iv)).decryptor()
    u = padding.PKCS7(128).unpadder()
    try:
        data = u.update(d.update(blob[16:]) + d.finalize()) + u.finalize()
    except ValueError:
        raise Fail('Wrong password, or the encrypted file is damaged.')
    try:
        fingerprint(data)
    except Fail:
        raise Fail('Wrong password, or the encrypted file is damaged.')
    return data


def fingerprint(pem):
    """Identifies the key in messages: SHA-256 of its public key, first 8 bytes."""
    try:
        k = serialization.load_pem_private_key(pem, password=None)
    except (ValueError, TypeError, UnsupportedAlgorithm):
        raise Fail('Not a private key in PEM format.')
    der = k.public_key().public_bytes(serialization.Encoding.DER,
                                      serialization.PublicFormat.SubjectPublicKeyInfo)
    return hashlib.sha256(der).hexdigest()[:16]


def write_private(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + '.tmp'
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)


def write_file(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)


def rerun_cmake(project):
    """Have every build directory run CMake again on its next build. ESP-IDF checks for the key
    only when CMake runs, and a run while the key was missing (menuconfig, reconfigure, a build)
    leaves a target that fails the next build with the advice to generate a new key. A newer
    CMakeLists.txt makes CMake run again first; its content is left as it is."""
    path = os.path.join(project, 'CMakeLists.txt')
    if os.path.exists(path):
        os.utime(path, None)


def generate_args(config):
    """espsecure arguments for the scheme the build signs with."""
    if config.get('CONFIG_SECURE_SIGNED_APPS_ECDSA_SCHEME') == 'y':
        return ['--version', '1']
    if config.get('CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME') == 'y':
        return ['--version', '2', '--scheme', 'rsa3072']
    if config.get('CONFIG_SECURE_SIGNED_APPS_ECDSA_V2_SCHEME') == 'y':
        bits = '384' if config.get('CONFIG_SECURE_BOOT_ECDSA_KEY_LEN_384_BITS') == 'y' else '256'
        return ['--version', '2', '--scheme', 'ecdsa' + bits]
    return None


def check_ignored(project, path, rel):
    """The plain key must never reach git: once committed it stays in the history for good.
    Checked before the key is written; a project outside git (or without git) is not checked."""
    try:
        r = subprocess.run(['git', '-C', project, 'check-ignore', '-q', path],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError:
        return
    if r.returncode != 1:
        return
    if os.path.basename(os.path.dirname(path)).endswith('.nosync'):
        raise Fail('git would track the plain key %s. Add *.nosync/ to .gitignore, then run this '
                   'again.' % rel)
    raise Fail('git would track the plain key %s. Either set\n\n'
               '    CONFIG_SECURE_BOOT_SIGNING_KEY="keys.nosync/signing_key.pem"\n\n'
               'with *.nosync/ in .gitignore, or add %s to .gitignore; then run this again.'
               % (rel, os.path.relpath(path, project)))


def ask_new_password():
    while True:
        a = getpass.getpass('New password for the encrypted copy: ')
        if len(a) < MIN_PASSWORD:
            print('At least %d characters.' % MIN_PASSWORD)
            continue
        if getpass.getpass('Repeat it: ') == a:
            return a
        print('The two do not match.')


def cmd_init(project):
    config, source = load_config(project)
    if config.get('CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES') != 'y':
        defaults = read_config(os.path.join(project, 'sdkconfig.defaults')) or {}
        if defaults.get('CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT') == 'y':
            if source == 'sdkconfig':
                raise Fail('sdkconfig.defaults turns signing on, but sdkconfig was generated before '
                           'that and keeps it off. Delete sdkconfig (the next build makes it again '
                           'from sdkconfig.defaults) or turn it on in menuconfig, then run init again.')
            # The scheme, hence the key type, depends on the chip and its revision: only the
            # generated sdkconfig tells it.
            raise Fail('sdkconfig is not generated yet, and it decides the key type. Run\n\n'
                       '    idf.py -B build.nosync reconfigure\n\nthen init again.')
        raise Fail('This project does not sign its builds (%s). Add to sdkconfig.defaults:\n\n%s\n'
                   '%sthen run init again.' % (source, SETTINGS,
                   'delete sdkconfig (or set the same in menuconfig), ' if source == 'sdkconfig' else ''))
    rel, key, enc = key_paths(project, config)
    if os.path.exists(enc):
        raise Fail('%s already exists: this product has a key. Use unlock; a new key would make '
                   'its devices refuse every new image.' % os.path.relpath(enc, project))
    check_ignored(project, key, rel)

    if os.path.exists(key):
        with open(key, 'rb') as f:
            pem = f.read()
        try:
            fingerprint(pem)
        except Fail as e:
            raise Fail('%s exists but cannot be used: %s' % (rel, e))
        print('%s exists without an encrypted copy: encrypting it.' % rel)
    else:
        args = generate_args(config)
        if args is None:
            raise Fail('Cannot tell the signing scheme from %s: run idf.py reconfigure and try again.'
                       % source)
        os.makedirs(os.path.dirname(key), exist_ok=True)
        # espsecure directly, not idf.py secure-generate-signing-key: that one needs a configured
        # build directory and leaves a log/ directory in the project.
        r = subprocess.run([sys.executable, '-m', 'espsecure', 'generate-signing-key'] + args + [key],
                           stdout=subprocess.DEVNULL)
        if r.returncode != 0 or not os.path.exists(key):
            raise Fail('espsecure could not generate the key (run this in the IDF Python environment).')
        if os.name != 'nt':
            os.chmod(key, 0o600)
        with open(key, 'rb') as f:
            pem = f.read()
        rerun_cmake(project)
        print('Generated %s (%s).' % (rel, ' '.join(args)))

    password = ask_new_password()
    blob = encrypt(pem, password)
    if decrypt(blob, password) != pem:
        raise Fail('The encrypted copy does not decrypt to the key; nothing written.')
    write_file(enc, blob)
    print('Wrote %s. Key %s.' % (os.path.relpath(enc, project), fingerprint(pem)))
    print('Next: keep the password in a password manager (losing it loses the key), and commit')
    print('      %s' % os.path.relpath(enc, project))


def cmd_unlock(project):
    config, source = load_config(project)
    if config.get('CONFIG_SECURE_BOOT_SIGNING_KEY') is None and source == 'sdkconfig':
        # A clone whose sdkconfig predates signing still finds the path its defaults give.
        config = read_config(os.path.join(project, 'sdkconfig.defaults')) or {}
        source = 'sdkconfig, sdkconfig.defaults'
    if config.get('CONFIG_SECURE_BOOT_SIGNING_KEY') is None:
        raise Fail('No CONFIG_SECURE_BOOT_SIGNING_KEY in %s: this project does not sign its builds.'
                   % source)
    rel, key, enc = key_paths(project, config)
    try:
        with open(enc, 'rb') as f:
            blob = f.read()
    except FileNotFoundError:
        raise Fail('%s not found. For a new product use init; for one that has shipped, restore '
                   'that file from the repository or a backup.' % os.path.relpath(enc, project))
    check_ignored(project, key, rel)

    pem = decrypt(blob, getpass.getpass('Password: '))
    if os.path.exists(key):
        with open(key, 'rb') as f:
            if f.read() == pem:
                print('%s is already there (key %s).' % (rel, fingerprint(pem)))
                return
        raise Fail('%s holds a different key; left as it is. Move it away and run unlock again.' % rel)
    write_private(key, pem)
    rerun_cmake(project)
    print('Wrote %s (key %s). Builds are signed again.' % (rel, fingerprint(pem)))


def cmd_passwd(project):
    """New password for the encrypted copy. Needs the old one, not the plain key, and leaves the
    plain key alone; the key itself does not change."""
    config, source = load_config(project)
    if config.get('CONFIG_SECURE_BOOT_SIGNING_KEY') is None and source == 'sdkconfig':
        config = read_config(os.path.join(project, 'sdkconfig.defaults')) or {}
        source = 'sdkconfig, sdkconfig.defaults'
    if config.get('CONFIG_SECURE_BOOT_SIGNING_KEY') is None:
        raise Fail('No CONFIG_SECURE_BOOT_SIGNING_KEY in %s: this project does not sign its builds.'
                   % source)
    rel, key, enc = key_paths(project, config)
    try:
        with open(enc, 'rb') as f:
            blob = f.read()
    except FileNotFoundError:
        raise Fail('%s not found.' % os.path.relpath(enc, project))

    pem = decrypt(blob, getpass.getpass('Current password: '))
    password = ask_new_password()
    new = encrypt(pem, password)
    if decrypt(new, password) != pem:
        raise Fail('The new copy does not decrypt to the key; the old one is left as it is.')
    write_file(enc, new)
    print('Wrote %s with the new password (key %s, unchanged). Commit it.'
          % (os.path.relpath(enc, project), fingerprint(pem)))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('-C', dest='project', default='.', help='project directory (default: current)')
    ap.add_argument('command', choices=['init', 'unlock', 'passwd'])
    a = ap.parse_args()
    project = os.path.abspath(a.project)
    try:
        {'init': cmd_init, 'unlock': cmd_unlock, 'passwd': cmd_passwd}[a.command](project)
    except Fail as e:
        print('Error: %s' % e, file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print()
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
