"""Headless tests: python3 -m unittest -v test_heizung_ui.py"""
import copy
import random
import unittest
from unittest.mock import patch

from schedule_model import *
from schedule_editor import ScheduleEditor
from ems_transport import OfflineTransport
from heizung_ui import HeizungDashboard


class ModelTests(unittest.TestCase):
    def setUp(self):
        self.p = demo_programs()

    def test_reference_values_and_wrap(self):
        a,b = self.p[1], self.p[2]
        self.assertEqual(intervals(a,0), [(0,2,3),(2,34,1),(34,96,3)])
        self.assertEqual(intervals(b,0), [(0,24,1),(24,32,3),(32,64,1),(64,92,3),(92,96,1)])
        self.assertEqual(intervals(b,5), [(0,32,1),(32,92,3),(92,96,1)])
        empty = [3,255]*42
        self.assertEqual(intervals(empty, 1), [(0,96,None)])
        put(empty,4,0,9,92)
        self.assertEqual(intervals(empty,0), [(0,96,9)])
        self.assertEqual(intervals(empty,4), [(0,96-4,9),(92,96,9)])

    def test_raw_validation(self):
        good = dict(status="READ",program=1,active_program=1,format=1,complete=True,data=self.p[1])
        self.assertEqual(parse_program(good,1)[2],self.p[1])
        for bad in (dict(complete=False),dict(status="VERIFIED"),dict(data=[0]*83),
                    dict(data=[0]*83+[True]),dict(data=[256]*84),dict(program=2),
                    dict(active_program=0)):
            with self.assertRaises(ScheduleError):
                parse_program(dict(good,**bad),1)

    def test_no_duplicate_or_unordered(self):
        a = self.p[1]
        with self.assertRaises(ScheduleError):
            change_tick(a,0,0,-3)
        with self.assertRaises(ScheduleError):
            change_tick(a,0,0,32)
        with self.assertRaises(ScheduleError):
            change_tick(a,0,1,-32)
        edited = change_tick(a,0,0,1)
        self.assertEqual(pair(edited,0,0),(1,3))
        self.assertEqual(pair(a,0,0),(1,2))

    def test_add_and_preserve_holes(self):
        a = [3,255]*42
        put(a,0,0,1,1)
        put(a,0,4,3,80)
        b = add_point(a,0,30)
        self.assertEqual(pair(b,0,0),(1,1))
        self.assertEqual(pair(b,0,4),(3,80))
        self.assertEqual(len(day_points(b,0)),3)
        validate(b)

    def test_unknown_untouched(self):
        a = self.p[1]
        put(a,0,1,6,34)
        for func in (clear_slot,toggle_level):
            with self.assertRaises(ScheduleError):
                func(a,0,1)
        with self.assertRaises(ScheduleError):
            copy_day(a,0,a,1)
        b = change_tick(a,0,0,1)
        self.assertEqual(pair(b,0,1),(6,34))
        self.assertEqual(len(plan_changes(a,b,1)),1)
        put(b,0,1,3,34)
        with self.assertRaises(ScheduleError):
            plan_changes(a,b,1)

    def test_semantic_empty(self):
        a,b = list(self.p[1]),list(self.p[1])
        put(b,0,5,3,255)
        self.assertTrue(same_schedule(a,b))
        self.assertEqual(plan_changes(a,b,1),[])
        b = clear_slot(b,0,0)
        cmd = plan_changes(a,b,1)[0]
        self.assertEqual(cmd["command"], "schedule-clear")
        self.assertTrue(verified_step(dict(status="VERIFIED",ack=True,offset=0,data=[3,255]),cmd))
        self.assertFalse(verified_step(dict(status="VERIFIED",ack=True,offset=0,data=[3,0]),cmd))

    def test_write_order_avoids_transient_overlap(self):
        a = [1,255]*42
        put(a,0,0,1,10)
        put(a,0,1,3,20)
        b = list(a)
        put(b,0,0,1,25)
        put(b,0,1,3,30)
        cmds = plan_changes(a,b,1)
        self.assertEqual([x["slot"] for x in cmds],[1,0])

    def test_copy_and_randomized_plan_roundtrip(self):
        rng = random.Random(123)
        for i in range(300):
            a,b = [1,255]*42,[3,255]*42
            for day in range(7):
                for data in (a,b):
                    n=rng.randrange(7)
                    for slot,tick in zip(sorted(rng.sample(range(6),n)),sorted(rng.sample(range(96),n))):
                        put(data,day,slot,rng.choice([1,3]),tick)
            target=copy_week(b,a)
            cmds=plan_changes(a,target,2)
            steps=copy.copy(a)
            for cmd in cmds:
                d,s=cmd["day"],cmd["slot"]
                if cmd["command"]=="schedule-clear":
                    put(steps,d,s,pair(steps,d,s)[0],255)
                else:
                    put(steps,d,s,cmd["value"],cmd["minutes"]//15)
                validate(steps)
            self.assertTrue(same_schedule(steps,target))
            self.assertEqual(len(cmds),sum(semantic_pair(pair(a,d,s))!=semantic_pair(pair(target,d,s))
                                           for d in range(7) for s in range(6)))


class FakeProgress:
    def configure(self, **kw):
        pass


class FakeApp:
    def __init__(self):
        # Create simulator without Tk; use its pure response logic.
        sim = OfflineTransport.__new__(OfflineTransport)
        sim.programs, sim.active = demo_programs(), 1
        self.sim = sim
        self.active_tx = None
        self.connected = True
        self.schedule_timeout = 90
        self.calls = []
        self.failure = None
        self.on_read = None

    def request(self, cmd, cb, timeout=None, **kw):
        self.calls.append((cmd,dict(kw)))
        if self.failure and cmd in ("schedule-write","schedule-clear"):
            if sum(c in ("schedule-write","schedule-clear") for c,_ in self.calls) == self.failure:
                cb({"status":"RESULT_UNKNOWN"})
                return
        if cmd == "schedule-read" and self.on_read:
            self.on_read()
        cb(self.sim.response(dict(kw,id=str(len(self.calls)),command=cmd)))

    def describe(self,r):
        return r["status"]


class HeadlessEditor(ScheduleEditor):
    def __init__(self, app):
        # Do not initialize tk.Frame: only transaction code is tested.
        self.app, self.program, self.day, self.active = app, 2, 0, 1
        self.original={2:list(app.sim.programs[2])}
        self.work={2:list(app.sim.programs[2])}
        self.formats={2:1}
        self.uncertain,self.conflicts=set(),set()
        self.pending_recovery=None
        self.busy=False
        self.progress=FakeProgress()
        self.message=""
    def refresh(self):
        pass
    def set_status(self,message,color=None):
        self.message=message


class TransactionTests(unittest.TestCase):
    def test_success_and_final_read(self):
        a=FakeApp()
        e=HeadlessEditor(a)
        e.work[2]=change_tick(e.work[2],0,0,1)
        e.work[2]=change_tick(e.work[2],0,2,1)
        e.save()
        self.assertEqual([c for c,_ in a.calls],["schedule-read","schedule-write","schedule-write","schedule-read"])
        self.assertFalse(e.dirty())
        self.assertIn("vollständig rückgelesen",e.message)

    def test_external_change_blocks_all_writes(self):
        a=FakeApp(); e=HeadlessEditor(a)
        e.work[2]=change_tick(e.work[2],0,0,1)
        a.sim.programs[2]=change_tick(a.sim.programs[2],1,0,1)
        e.save()
        self.assertEqual([c for c,_ in a.calls],["schedule-read"])
        self.assertTrue(e.dirty())
        self.assertIn(2,e.conflicts)

    def test_partial_save_no_retry_or_rollback(self):
        a=FakeApp(); e=HeadlessEditor(a)
        e.work[2]=change_tick(e.work[2],0,0,1)
        e.work[2]=change_tick(e.work[2],0,1,1)
        e.work[2]=change_tick(e.work[2],0,2,1)
        a.failure=2
        e.save()
        self.assertEqual([c for c,_ in a.calls],["schedule-read","schedule-write","schedule-write","schedule-read"])
        self.assertEqual(e.work[2],a.sim.programs[2])
        self.assertFalse(e.dirty())
        self.assertIn("1/3",e.message)

    def test_active_confirmation_rechecks(self):
        a=FakeApp(); e=HeadlessEditor(a); a.sim.active=2
        e.work[2]=change_tick(e.work[2],0,0,1)
        with patch("schedule_editor.touch_confirm",return_value=False):
            e.save()
        self.assertEqual([c for c,_ in a.calls],["schedule-read"])
        a.calls.clear()
        with patch("schedule_editor.touch_confirm",return_value=True):
            e.save()
        self.assertEqual([c for c,_ in a.calls],["schedule-read","schedule-read","schedule-write","schedule-read"])

    def test_program_activation(self):
        a=FakeApp(); e=HeadlessEditor(a)
        with patch("schedule_editor.touch_confirm",return_value=True):
            e.activate()
        self.assertEqual([c for c,_ in a.calls],["schedule-read","program","program-read"])
        self.assertEqual(e.active,2)

    def test_one_outstanding_request_and_unique_ids(self):
        class FakeTransport:
            def __init__(self):self.sent=[]
            def send(self,*v):self.sent.append(v)
        class Dummy:
            request=HeizungDashboard.request
            _complete=HeizungDashboard._complete
            active_tx=None
            session="one"
            connected=True
            def __init__(self):self.transport=FakeTransport()
            def set_controls(self):pass
        d=Dummy();out=[]
        d.request("hc",out.append,hc=1)
        d.request("auto",out.append,hc=1)
        self.assertEqual(out,[{"status":"BUSY"}])
        d._complete({"status":"READ"})
        d.request("program-read",out.append,hc=1)
        self.assertEqual(len(d.transport.sent),2)
        self.assertNotEqual(d.transport.sent[0][0]["id"],d.transport.sent[1][0]["id"])


if __name__=="__main__":
    unittest.main()
