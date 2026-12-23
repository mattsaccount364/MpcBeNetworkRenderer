"""The Pi connection. Sudo inherits the real console, never a password pipe."""
import base64
import json
from pathlib import Path
import shlex
import subprocess
import sys
from .common import ROOT, run


class Pi:
    def __init__(self, cfg):
        self.cfg = cfg
        self.target = cfg['pi_user'] + '@' + cfg['pi_host']
        self.options = ['-i', cfg['identity'], '-o', 'IdentitiesOnly=yes', '-o',
                        'BatchMode=yes', '-o', 'StrictHostKeyChecking=yes',
                        '-o', 'ConnectTimeout=8', '-o', 'ServerAliveInterval=5',
                        '-o', 'ServerAliveCountMax=3']

    def call(self, action, **params):
        parameters = dict(self.cfg, **params)
        helper = (ROOT / 'mpcna/pi_host.py').read_text(encoding='utf-8')
        script = "__name__='remote_helper'\n" + helper + '\n'
        script += 'print(json.dumps(main(' + repr(action) + ',' + repr(parameters) + ')))\n'
        return json.loads(run(['ssh', *self.options, self.target, 'python3 -'],
                              input=script, capture=True))

    def upload(self, source, destination):
        # All destination paths are generated from validated home/release IDs.
        run(['scp', *self.options, source, self.target + ':' + destination])

    def sudo(self, action, helper, **params):
        if not sys.stdin.isatty():
            raise RuntimeError('Activation needs an interactive terminal for sudo. '
                               'Run this command in Windows Terminal/PowerShell; staging is complete.')
        payload = base64.b64encode(json.dumps(dict(self.cfg, **params)).encode()).decode()
        command = shlex.join(['sudo', '--', 'python3', helper, action, payload])
        # No stdin/stdout redirection: OpenSSH owns password entry in the terminal.
        run(['ssh', '-tt', *self.options, self.target, command])
