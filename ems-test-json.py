#!/usr/bin/env python3
"""EMS command regression tests A-J, via emsCommand -j / -V only.
No automatic retry or rollback on uncertain outcomes. Linux / Python 3.
"""
import argparse
import datetime as dt
import fcntl
import json
import os
import re
import shlex
import signal
import subprocess
import sys
import time

class Stop(Exception):
    pass


class Tests:
    def __init__(self, args, log):
        self.args = args
        self.logfile = log
        self.pid = self.get_pid()
        self.recovery = []
        self.ids = set()
        self.passed = self.skipped = 0

    def log(self, text):
        print(text, flush=True)
        print(text, file=self.logfile, flush=True)

    def get_pid(self):
        p = subprocess.run(['systemctl', 'show', '-p', 'MainPID', '--value', self.args.unit],
                           capture_output=True, text=True, timeout=5)
        pid = p.stdout.strip()
        if p.returncode or not re.fullmatch(r'[1-9][0-9]*', pid):
            raise Stop('emsSerio not running or MainPID unavailable')
        return pid

    def check_pid(self):
        if self.get_pid() != self.pid:
            raise Stop('emsSerio restarted; stop testing')

    def exchange(self, write, target, typ, off, count, cmd, expected=None):
        self.check_pid()
        argv = [self.args.command, '-w' if write else '-s', '-j', '-T', str(self.args.timeout)]
        if write:
            argv += ['-V']
        argv += list(map(str, cmd))
        self.log(dt.datetime.now().strftime('%H:%M:%S') + ' ' + shlex.join(argv))
        try:
            p = subprocess.run(argv, capture_output=True, text=True,
                               timeout=(2 if write else 1)*self.args.timeout/1000+5)
        except subprocess.TimeoutExpired as e:
            raise Stop('CLI timeout; result unknown, no retry') from e
        self.log('stdout: ' + p.stdout.strip())
        if p.stderr:
            self.log('stderr: ' + p.stderr.strip())
        self.log('Exit-Code: ' + str(p.returncode))
        self.check_pid()
        if p.returncode != 0:
            raise Stop('Nonzero CLI exit; inspect current value before any further write')
        try:
            r = json.loads(p.stdout)
            if not isinstance(r, dict):
                raise ValueError('not an object')
            tid = r['id']
            if not isinstance(tid, str) or not re.fullmatch(r'[0-9a-fA-F]{16}', tid) or int(tid,16)==0 or tid.lower() in self.ids:
                raise ValueError('invalid or duplicate transaction ID')
            self.ids.add(tid.lower())
            data = r['data']
            if (r['status'] != ('VERIFIED' if write else 'READ') or
                    int(r['target'],16) != target or int(r['type'],16) != typ or
                    type(r['offset']) is not int or r['offset'] != off or
                    r['ack'] is not write or not isinstance(data,list) or len(data)!=count or
                    any(type(x) is not int or not 0<=x<=255 for x in data)):
                raise ValueError('unexpected status/header/data')
            if write and (type(r.get('expected')) is not int or r['expected'] != expected or data != [expected]):
                raise ValueError('unexpected verified value')
        except (ValueError, KeyError, TypeError) as e:
            raise Stop(f'Invalid or unexpected JSON result: {e}; no retry') from e
        return data

    def hc(self):
        return self.exchange(False,0x10,0x2b9,0,11,['hc',1])

    def one(self, target, typ, off, cmd):
        return self.exchange(False,target,typ,off,1,cmd)[0]

    def write(self, target, typ, off, expected, cmd):
        self.exchange(True,target,typ,off,1,cmd,expected)

    def approve(self, msg):
        self.log(msg)
        try:
            return input('Execute including restoration? [y/N] ').strip().lower() in ('y','j')
        except EOFError as e:
            raise Stop('Input closed') from e

    def skip(self, msg):
        self.skipped += 1
        self.log('SKIP: ' + msg)

    def done(self, msg):
        self.recovery = []
        self.passed += 1
        self.log('PASS: ' + msg + ' (original value verified)')

    def hint(self, *commands):
        self.recovery = ['sudo ' + shlex.join([self.args.command] + list(map(str,c))) for c in commands]

    def hc_temp(self, label, name, off):
        initial = self.hc()
        old, comfort, eco = initial[off], initial[2], initial[4]
        if not (10<=old<=60 and 10<=eco<=comfort<=60):
            return self.skip(label + ': unfamiliar temperatures')
        candidates = [x for x in (old+1,old-1) if 10<=x<=60 and
                      (name!='eco' or x<=comfort) and (name!='comfort' or x>=eco)]
        if not candidates:
            return self.skip(label + ': no suitable test value')
        new = candidates[0]
        if not self.approve(f'{label}: {name} {old/2:.1f} -> {new/2:.1f} -> {old/2:.1f} C'):
            return self.skip(label + ': declined')
        if self.hc() != initial:
            raise Stop('HC parameters changed during approval; restart after inspection')
        self.hint(['-s','-j','hc',1], ['-w','-V','-j',name,1,f'{old/2:.1f}'])
        self.write(0x10,0x2b9,off,new,[name,1,f'{new/2:.1f}'])
        self.write(0x10,0x2b9,off,old,[name,1,f'{old/2:.1f}'])
        if self.hc() != initial:
            raise Stop('Original HC block differs')
        self.done(label)

    def dhw_temp(self, label, low=False):
        name, off, minimum, read = ('dhw-temp-low',18,35,'dhw-read-low') if low else ('dhw-temp',6,40,'dhw-read')
        # Read both setpoints to avoid reversing the regular/reduced relationship.
        def snapshot():
            return (self.one(8,0xea,6,['dhw-read']),self.one(8,0xea,18,['dhw-read-low']))
        initial = snapshot()
        high, reduced = initial
        old = reduced if low else high
        if not (40<=high<=60 and 35<=reduced<=high):
            return self.skip(label + ': unfamiliar DHW settings')
        # Do not lower existing temperatures for the test; only +1 if possible.
        new = old+1
        if new>60 or (low and new>high):
            return self.skip(label + ': no suitable +1 C test')
        if not self.approve(f'{label}: {name} {old} -> {new} -> {old} C. Short test only; do not approve unsuitable temperatures.'):
            return self.skip(label + ': declined')
        if snapshot()!=initial:
            raise Stop('DHW settings changed during approval')
        flags=['-L',old,'-H',new]
        assert old>=minimum
        self.hint(['-s','-j',read], ['-w','-V','-j',*flags,name,old])
        self.write(8,0xea,off,new,[*flags,name,new])
        self.write(8,0xea,off,old,[*flags,name,old])
        if snapshot()!=initial:
            raise Stop('Original DHW setpoints not restored')
        self.done(label)

    def modes(self):
        initial=self.hc()
        old, override, manual=initial[0],initial[8],initial[10]
        if old not in (0,255) or override!=255 or not 10<=manual<=60:
            return self.skip('F-H: unfamiliar mode/setpoint or existing override')
        temp=manual+1 if manual<60 else manual-1
        restore='auto' if old==255 else 'manual'
        if not self.approve(f'F-H: test auto/manual, temporary {temp/2:.1f} C and clear; schedule may become active. Restore {restore}.'):
            return self.skip('F-H: declined')
        if self.hc()!=initial:
            raise Stop('HC parameters changed during approval')
        self.hint(['-s','-j','hc',1], ['-w','-V','-j','clear',1], ['-w','-V','-j',restore,1],
                  ['-w','-V','-j','manual-temp',1,f'{manual/2:.1f}'])
        if old==255:
            self.write(0x10,0x2b9,0,0,['manual',1])
        self.write(0x10,0x2b9,0,255,['auto',1])
        self.log('Waiting 3 seconds for RC310 mode change')
        time.sleep(3)

        if self.hc()[8]!=255:
            raise Stop('Unexpected override after mode switch')
        self.write(0x10,0x2b9,8,temp,['temporary',1,f'{temp/2:.1f}'])
        self.write(0x10,0x2b9,8,255,['clear',1])
        if old==0:
            self.write(0x10,0x2b9,0,0,['manual',1])
        if self.hc()!=initial:
            raise Stop('Original HC block differs')
        self.done('F-H: auto/manual, temporary, clear')

    def simple(self, label, name, target, typ, off, read):
        old=self.one(target,typ,off,[read])
        if name=='dhw-mode':
            if old not in (3,4):
                return self.skip(label + ': only tested schedule modes 3/4 allowed')
            new=7-old; flags=[]
            warning='DHW schedule may change.'
        else:
            if not 21<=old<=90:
                return self.skip(label + ': flow limit outside reversible CLI range')
            new=old-1; flags=['-F',old]
            warning='Approve only if both flow limits are suitable for the installation.'
        if not self.approve(f'{label}: {name} {old} -> {new} -> {old}. {warning}'):
            return self.skip(label + ': declined')
        if self.one(target,typ,off,[read])!=old:
            raise Stop('Parameter changed during approval')
        self.hint(['-s','-j',read], ['-w','-V','-j',*flags,name,old])
        self.write(target,typ,off,new,[*flags,name,new])
        self.write(target,typ,off,old,[*flags,name,old])
        if self.one(target,typ,off,[read])!=old:
            raise Stop('Original value not restored')
        self.done(label)

    def run(self):
        self.log(f'EMS JSON tests; daemon PID={self.pid}; no concurrent control commands or RC310 changes.')
        self.exchange(False,0x10,2,0,8,['identify'])
        self.log('Read-only preflight OK.')
        groups={
            'A':lambda:self.hc_temp('A','manual-temp',10),
            'B':lambda:self.dhw_temp('B'),
            'C':lambda:self.dhw_temp('C',True),
            'D':lambda:self.hc_temp('D','comfort',2),
            'E':lambda:self.hc_temp('E','eco',4),
            'F-H':self.modes,
            'I':lambda:self.simple('I','dhw-mode',0x10,0x2f5,2,'dhw-mode'),
            'J':lambda:self.simple('J','max-flow',8,0xe6,1,'flow-read')}
        selected=self.args.groups or list(groups)
        for g in groups:
            if g in selected:
                groups[g]()
        self.log(f'Finished: {self.passed} groups passed, {self.skipped} skipped ({len(selected)} selected).')
        return 2 if self.skipped else 0


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--command',default=os.getenv('EMS_COMMAND','./emsCommand'))
    parser.add_argument('--unit',default=os.getenv('EMS_UNIT','emsSerio.service'))
    parser.add_argument('--timeout',type=int,default=12000,help='ms per EMS transaction (6000..60000)')
    parser.add_argument('--log',default='ems-test-json-'+dt.datetime.now().strftime('%Y%m%d-%H%M%S')+'.log')
    parser.add_argument('--groups',nargs='+',choices=['A','B','C','D','E','F-H','I','J'],help='default: all groups')
    a=parser.parse_args()
    if not 6000<=a.timeout<=60000 or (a.groups and len(set(a.groups))!=len(a.groups)):
        parser.error('Invalid timeout or duplicate test group')
    if os.geteuid()!=0 or not sys.stdin.isatty():
        parser.error('Run with sudo in an interactive terminal')
    os.umask(0o077)
    try:
        with open('/run/lock/ems-test-rest.lock','a') as lock:
            fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
            with open(a.log,'x') as log:
                t=None; rc=1
                def terminate(signum, frame):
                    raise KeyboardInterrupt
                signal.signal(signal.SIGTERM,terminate)
                try:
                    t=Tests(a,log)
                    rc=t.run()
                except KeyboardInterrupt:
                    rc=130
                    print('STOP: interrupted, result may be unknown',flush=True)
                    print('STOP: interrupted, result may be unknown',file=log,flush=True)
                except (Stop,OSError,subprocess.SubprocessError) as e:
                    print('STOP:',e,flush=True)
                    print('STOP:',e,file=log,flush=True)
                finally:
                    if t and t.recovery:
                        t.log('ATTENTION: original settings may not be restored. Read first; only restore values that differ, after checking daemon/bus state. No automatic retry or rollback.')
                        for line in t.recovery: t.log('  '+line)
                    print(f'Log: {a.log} (exit={rc})',flush=True)
                    print(f'Log: {a.log} (exit={rc})',file=log,flush=True)
                return rc
    except OSError as e:
        print('STOP:',e,file=sys.stderr)
        return 1

if __name__=='__main__':
    sys.exit(main())
