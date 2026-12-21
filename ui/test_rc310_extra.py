import unittest
from rc310_extra import (normalize_dhw, dhw_wire_request, verified_dhw,
                         curve_snapshot, curve_plan)
from schedule_model import plan_changes, ScheduleError, EMPTY
from ems_transport import OfflineTransport
from schedule_model import demo_programs

class ExtraTests(unittest.TestCase):
    def setUp(self):
        sim=OfflineTransport.__new__(OfflineTransport)
        sim.active=1;sim.programs=demo_programs()
        sim.dhw_week=[2,32,1,60,2,88,1,95,2,255,2,255]*7
        sim.curve_values=[0,40,0,0,65,45,16,1,28,30,0]
        self.sim=sim

    def request(self,command,**kw):
        return self.sim.response(dict(id="test",command=command,**kw))

    def test_schedule_mapping_roundtrip(self):
        raw=self.request("dhw-schedule-read")
        d=normalize_dhw(raw)["data"]
        self.assertEqual(d[:12],[3,32,1,60,3,88,1,95,3,255,3,255])
        new=list(d);new[3]=61;new[5]=EMPTY
        for req in plan_changes(d,new,1):
            cmd,wire=dhw_wire_request(req,d)
            res=self.request(cmd,**wire)
            self.assertTrue(verified_dhw(res,cmd,wire))
        self.assertEqual(normalize_dhw(self.request("dhw-schedule-read"))["data"],[3,32,1,61,3,255,1,95,3,255,3,255]+d[12:])

    def test_unknown_level_rejected(self):
        raw=self.request("dhw-schedule-read")
        raw["data"][0]=3
        with self.assertRaises(ScheduleError): normalize_dhw(raw)

    def test_bad_reply(self):
        raw=self.request("dhw-schedule-read")
        raw["complete"]=False
        with self.assertRaises(ScheduleError): normalize_dhw(raw)

    def snapshot(self):
        return curve_snapshot(self.request("curve-read"), self.request("curve-settings-read"),self.request("outdoor-settings-read"))

    def test_curve_plan(self):
        old=self.snapshot()
        self.assertEqual(old[:4],(28,65,90,-10))
        self.assertEqual(curve_plan(old,[70,75]),[("curve-end",75,65),("curve-base",70,28)])
        self.assertEqual(curve_plan(old,[27,60]),[("curve-base",27,28),("curve-end",60,65)])
        with self.assertRaises(ScheduleError):curve_plan(old,[35,31])
        with self.assertRaises(ScheduleError):curve_plan(old,[20,91])

    def test_curve_roundtrip(self):
        old=self.snapshot()
        for cmd,value,prior in curve_plan(old,[29,64]):
            r=self.request(cmd,hc=1,value=value,old_value=prior)
            self.assertEqual(r["data"],[value])
        self.assertEqual(self.snapshot()[:2],(29,64))

    def test_native_charge(self):
        self.assertEqual(self.request("dhw-status-read")["data"][0],0)
        self.request("dhw-charge",value=1)
        self.assertEqual(self.request("dhw-settings-read")["data"][10:12],[2,255])
        self.assertEqual(self.request("dhw-status-read")["data"][0],1)
        self.request("dhw-charge",value=0)
        self.assertEqual(self.request("dhw-status-read")["data"][0],0)

if __name__=="__main__":unittest.main()
