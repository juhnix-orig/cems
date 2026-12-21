"""MQTT worker and offline simulation. No tkinter calls from any worker."""
import json
import queue
import threading
import time
import uuid

from schedule_model import demo_programs, offset, EMPTY

REQUEST = "ems/command/request"
RESULT = "ems/command/result/"
RESULT_WILDCARD = RESULT + "#"


class MqttTransport:
    """Fresh MQTT client after each disconnect: do not resend pending commands
    on a new connection. QoS 1 can deliver duplicates on the wire, so each
    request still carries a UUID for server-side deduplication.
    """
    def __init__(self, broker, port, user, password, topics, events):
        self.broker, self.port, self.user, self.password = broker, port, user, password
        self.topics, self.events = topics, events
        self.requests = queue.Queue()
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def send(self, payload, session, deadline):
        self.requests.put((dict(payload), session, deadline))

    def close(self):
        self.stop_event.set()

    def _emit(self, *event):
        self.events.put(event)

    def _run(self):
        try:
            import paho.mqtt.client as mqtt
        except ImportError:
            self._emit("state", False, None, "paho-mqtt fehlt – siehe README")
            return
        pause = 1
        while not self.stop_event.is_set():
            session = uuid.uuid4().hex
            ready = False
            failed = False
            sub_mid = None
            try:
                # The original program required paho 2.x; also support 1.x.
                if hasattr(mqtt, "CallbackAPIVersion"):
                    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2,
                                         client_id="ems-ui-" + session[:16],
                                         clean_session=True, reconnect_on_failure=False)
                else:
                    client = mqtt.Client(client_id="ems-ui-" + session[:16], clean_session=True,
                                         reconnect_on_failure=False)
                if self.user:
                    client.username_pw_set(self.user, self.password)

                def connected(cl, ud, flags, reason, *args):
                    nonlocal failed, sub_mid
                    if reason == 0:
                        rc, sub_mid = cl.subscribe([(RESULT_WILDCARD, 1)] +
                                                   [(t, 1) for t in self.topics.values()])
                        if rc != mqtt.MQTT_ERR_SUCCESS:
                            failed = True
                    else:
                        failed = True

                def subscribed(cl, ud, mid, codes, *args):
                    nonlocal ready
                    if mid == sub_mid and len(codes) == len(self.topics) + 1 and all(
                            not getattr(c, "is_failure", False) and c != 128 for c in codes):
                        ready = True
                        self._emit("state", True, session, "MQTT verbunden")
                    elif mid == sub_mid:
                        # Denied subscription: no commands until a usable subscription.
                        nonlocal failed
                        failed = True

                def disconnected(*args):
                    nonlocal failed
                    failed = True

                def message(cl, ud, msg):
                    raw = msg.payload.decode("utf-8", errors="replace").strip()
                    if msg.topic.startswith(RESULT):
                        self._emit("result", session, msg.topic[len(RESULT):], raw)
                    else:
                        self._emit("telemetry", session, msg.topic, raw)

                client.on_connect, client.on_subscribe = connected, subscribed
                client.on_disconnect, client.on_message = disconnected, message
                client.connect(self.broker, self.port, 60)
                connected_at = time.monotonic()
                while not self.stop_event.is_set() and not failed:
                    if client.loop(timeout=0.1) != mqtt.MQTT_ERR_SUCCESS:
                        break
                    if not ready and time.monotonic() - connected_at > 12:
                        break
                    if not ready:
                        continue
                    pause = 1
                    while not self.stop_event.is_set():
                        try:
                            payload, token, deadline = self.requests.get_nowait()
                        except queue.Empty:
                            break
                        if token != session or time.monotonic() >= deadline:
                            continue
                        try:
                            info = client.publish(REQUEST, json.dumps(payload), qos=1, retain=False)
                            if info.rc != mqtt.MQTT_ERR_SUCCESS:
                                self._emit("send_error", session, payload["id"],
                                           f"MQTT-Sendefehler {info.rc}")
                        except Exception as exc:
                            self._emit("send_error", session, payload["id"], str(exc))
                try:
                    client.disconnect()
                except Exception:
                    pass
            except Exception as exc:
                self._emit("state", False, session, f"MQTT: {exc}")
            if self.stop_event.is_set():
                break
            self._emit("state", False, session, "MQTT getrennt – verbinde neu …")
            # Failed-session requests must never migrate to the next connection.
            while True:
                try:
                    self.requests.get_nowait()
                except queue.Empty:
                    break
            self.stop_event.wait(pause)
            pause = min(pause * 2, 15)


class OfflineTransport:
    """Explicit local simulator. Never creates a socket or MQTT client."""
    def __init__(self, root, events, topics):
        self.root, self.events, self.topics = root, events, topics
        self.session = "offline"
        self.programs, self.active = demo_programs(), 1
        self.comfort, self.eco, self.manual = 20.0, 18.0, 20.0
        self.automatic, self.temporary = True, None
        self.water = 45.0
        self.dhw_week = ([2,32,1,60,2,88,1,95,2,255,2,255]*5 +
                         [2,38,1,62,2,88,1,95,2,255,2,255]*2)
        self.curve_values = [0,40,0,0,65,45,16,1,28,30,0]
        self.charge_until=0.0
        self.closed = False
        self.events.put(("state", True, self.session, "OFFLINE – Simulation"))
        self._telemetry()

    def _telemetry(self):
        if self.closed:
            return
        target = (self.temporary if self.temporary is not None else self.comfort) if self.automatic else self.manual
        values = dict(opTime=273799, setWaterTemp=self.water, setTemperature=48,
                      tempBoiler=49.2, tempExhaust=51.1, tempWater=43.4,
                      tempOutside=0.6, tempInside=19.3, roomSetTemperature=target,
                      roomTargetTemperature=target, roomNextTemperature=self.eco,
                      roomNextSwitch=180, autoMode=int(self.automatic), loadingPump=0,
                      ecoMode=int(target == self.eco), burner=1, pump=1, circPump=0)
        for key, val in values.items():
            if key in self.topics:
                self.events.put(("telemetry", self.session, self.topics[key], str(val)))
        self.root.after(2000, self._telemetry)

    def send(self, p, session, deadline):
        def answer():
            if self.closed or session != self.session or time.monotonic() >= deadline:
                return
            r = self.response(p)
            self.events.put(("result", session, p["id"], json.dumps(r)))
        self.root.after(120, answer)

    def response(self, p):
        cmd = p["command"]
        program = p.get("program", self.active)
        r = dict(id=p["id"], status="VERIFIED", ack=True)
        if cmd in ("program-read", "schedule-read", "program", "schedule-write", "schedule-clear"):
            r.update(hc=1, program=program, active_program=self.active, format=1, complete=False)
        if cmd == "program-read":
            r["status"] = "READ"
        elif cmd == "schedule-read":
            r.update(status="READ", complete=True, data=list(self.programs[program]))
        elif cmd == "program":
            self.active = program
            r.update(active_program=program, data=[program], expected=program)
        elif cmd in ("schedule-write", "schedule-clear"):
            pos = offset(p["day"], p["slot"])
            data = self.programs[program]
            if cmd == "schedule-write":
                data[pos:pos+2] = [p["value"], p["minutes"] // 15]
            else:
                data[pos+1] = EMPTY
            r.update(offset=pos, data=data[pos:pos+2], expected=data[pos:pos+2])
        elif cmd == "hc":
            r.update(status="READ", data=[255 if self.automatic else 0, 46, int(self.comfort*2),
                     38, int(self.eco*2), 1, 0, 255,
                     255 if self.temporary is None else int(self.temporary*2),
                     0, int(self.manual*2)])
        elif cmd == "auto":
            self.automatic = True
        elif cmd == "manual":
            self.automatic = False
        elif cmd == "temporary":
            self.temporary = p["value"]
        elif cmd == "clear":
            self.temporary = None
        elif cmd == "comfort":
            self.comfort = p["value"]
        elif cmd == "eco":
            self.eco = p["value"]
        elif cmd == "manual-temp":
            self.manual = p["value"]
        elif cmd in ("dhw-settings-read","dhw-status-read"):
            active=time.monotonic()<getattr(self,"charge_until",0)
            if cmd=="dhw-settings-read":
                r.update(status="READ",ack=False,target="0x10",type="0x02F5",offset=0,
                         data=[1,255,4,2,0,255,12,1,0,8,2,255 if active else 0])
            else:r.update(status="READ",ack=False,target="0x10",type="0x031D",offset=0,data=[int(active),0,2 if active else 9,2 if active else 7])
        elif cmd=="dhw-charge":
            self.charge_until=time.monotonic()+1800 if p["value"] else 0
            r.update(target="0x10",type="0x02F5",offset=11,data=[255 if p["value"] else 0])
        elif cmd=="dhw-schedule-read":
            r.update(status="READ",ack=False,target="0x10",type="0x02FF",offset=0,complete=True,data=list(self.dhw_week))
        elif cmd in ("dhw-schedule-write","dhw-schedule-clear"):
            pos=offset(p["day"],p["slot"])
            self.dhw_week[pos:pos+2]=([p["value"],p["minutes"]//15] if cmd=="dhw-schedule-write" else [2,255])
            r.update(target="0x10",type="0x02FF",offset=pos,data=self.dhw_week[pos:pos+2])
        elif cmd in ("curve-read","curve-settings-read","outdoor-settings-read"):
            typ,data={"curve-read":("0x029B",[2,1,0,0,255,2,4,48,90]),
                      "curve-settings-read":("0x02AF",list(self.curve_values)),
                      "outdoor-settings-read":("0x0240",[60,0,3,0,0,0,0,0,255,2,246])}[cmd]
            r.update(status="READ",ack=False,target="0x10",type=typ,offset=0,data=data)
        elif cmd in ("curve-base","curve-end"):
            pos=8 if cmd=="curve-base" else 4
            self.curve_values[pos]=p["value"]
            r.update(target="0x10",type="0x02AF",offset=pos,data=[p["value"]])
        elif cmd == "dhw-temp":
            self.water = p["value"]
        elif cmd != "dhw-mode":
            r.update(status="OUT_OF_RANGE", ack=False)
        return r

    def close(self):
        self.closed = True
