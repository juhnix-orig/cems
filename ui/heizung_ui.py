#!/usr/bin/env python3
"""Buderus EMS touchscreen dashboard with RC310 weekly schedule editor."""
import argparse
import json
import math
import queue
import time
import uuid
import tkinter as tk

from ems_transport import MqttTransport, OfflineTransport
from schedule_editor import ScheduleEditor, BG, PANEL, TEXT, MUTED, BLUE, GREEN, YELLOW, RED, button
from schedule_model import byte_array
from rc310_extra import DhwScheduleEditor, CurveEditor, response_data
from schedule_editor import touch_confirm

BROKER = "192.168.17.1"
PORT = 1883
USER = ""
PASSWORD = ""
STALE_TIMEOUT_SEC = 10.0
SHOW_NEXT_SWITCH_TIME = True
CMD_TIMEOUT_SEC = 15.0
SCHEDULE_TIMEOUT_SEC = 90.0
TOPICS_IN = {
    "opTime": "ems/opTime",
    "setWaterTemp": "ems/setWaterTemp",
    "setTemperature": "ems/setTemperature",
    "tempBoiler": "ems/tempBoiler",
    "tempExhaust": "ems/tempExhaust",
    "tempWater": "ems/tempWater",
    "tempOutside": "ems/tempOutside",
    "tempInside": "ems/tempInside",
    "roomSetTemperature": "ems/roomSetTemperature",
    "roomTargetTemperature": "ems/roomTargetTemperature",
    "roomNextTemperature": "ems/roomNextTemperature",
    "roomNextSwitch": "ems/roomNextSwitch",
    "autoMode": "ems/autoMode",
    "loadingPump": "ems/loadingPump",
    "ecoMode": "ems/ecoMode",
    "burner": "ems/burner",     # actual burner state from MC110 E4
    "pump": "ems/pump",         # heating circulation pump
    "circPump": "ems/circPump", # DHW circulation pump
}
STATUS_MESSAGES = {
    "READ": "Daten gelesen",
    "ALREADY": "Zielzustand bereits erreicht",
    "STATE_CHANGED": "Anlagenstand extern geändert",
    "MODE_CHANGED": "Warmwasser nicht im eigenen Zeitprogramm",
    "CURVE_WRITES_DISABLED": "Heizkurven-Schreibzugriff gesperrt",
    "UNSUPPORTED_CURVE": "Heizkurve nicht unterstützt",
    "UNSUPPORTED_CHARGE": "Einmalladeparameter nicht unterstützt",
    "VERIFIED": "Befehl erfolgreich bestätigt",
    "MISMATCH": "Rücklesewert weicht ab",
    "VERIFY_UNKNOWN": "Gesendet, Rücklesung unklar",
    "RESULT_UNKNOWN": "Ergebnis unbekannt (nicht wiederholt)",
    "BUSY": "Steuerung beschäftigt – bitte warten",
    "WRITES_DISABLED": "Schreibzugriffe serverseitig gesperrt",
    "OUT_OF_RANGE": "Wert außerhalb des erlaubten Bereichs",
    "NACK": "Befehl vom Steuergerät abgelehnt",
    "ID_CONFLICT": "Auftrags-ID-Konflikt",
    "TIMEOUT": "Zeitüberschreitung – Ergebnis unbekannt",
    "DISCONNECTED": "MQTT getrennt – Ergebnis unbekannt",
    "NOT_CONNECTED": "MQTT nicht verbunden",
    "INVALID_RESPONSE": "Ungültige Serverantwort",
    "SEND_ERROR": "MQTT-Sendefehler – Ergebnis ggf. unbekannt",
}
LED_KEYS = ("burner", "pump", "loadingPump", "circPump")


class HeizungDashboard:
    def __init__(self, root, args):
        self.root, self.args = root, args
        root.title("EMS Heizungssteuerung" + (" – OFFLINE" if args.offline else ""))
        root.geometry("1024x600")
        root.attributes("-fullscreen", not args.windowed)
        root.configure(bg=BG)
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.bind("<Escape>", self.escape)
        self.schedule_timeout = args.schedule_timeout
        self.telemetry = {k: {"value": None, "ts": 0.0} for k in TOPICS_IN}
        self.by_topic = {v: k for k, v in TOPICS_IN.items()}
        self.value_labels, self.soll_labels, self.leds = {}, {}, {}
        self.interactive_widgets = []
        self.active_tx = None
        self.main_busy = False
        self.connected, self.session = False, None
        self.events = queue.Queue()
        self.level_temps = (None, None)
        self.selected_room_target = tk.StringVar(value="temporary")
        self.page = "home"
        self.last_hc_refresh = -float("inf")
        self.last_charge_refresh = -float("inf")
        self.charge_state = None
        self.closing = False
        self.home = tk.Frame(root, bg=BG)
        self.home.pack(fill="both", expand=True)
        self._build_home()
        self.editor = ScheduleEditor(self)
        self.dhw_editor = DhwScheduleEditor(self)
        self.curve_editor = CurveEditor(self)
        self.pages = {"editor": self.editor, "dhw": self.dhw_editor, "curve": self.curve_editor}
        self.transport = (OfflineTransport(root, self.events, TOPICS_IN) if args.offline else
                          MqttTransport(args.broker, args.port, USER, PASSWORD, TOPICS_IN, self.events))
        self.root.after(50, self.poll_events)
        self.root.after(200, self.refresh_ui_loop)
        self.set_controls()

    def _build_home(self):
        top = tk.Frame(self.home, bg="#222526", height=53)
        top.pack(fill="x", padx=12, pady=(8, 2))
        top.pack_propagate(False)
        for key, title in zip(LED_KEYS, ("Brenner", "U-Pumpe", "WW-Pumpe", "Zirkulation")):
            self.create_led(top, key, title)
        self.connection_label = tk.Label(top, text="OFFLINE" if self.args.offline else "MQTT: …",
                                        font=("Arial", 12, "bold"), bg="#222526", fg=MUTED)
        self.connection_label.pack(side="right", padx=10)
        self.lbl_status = tk.Label(self.home, text="Verbinde …", fg=MUTED, bg=BG,
                                   font=("Arial", 12), anchor="w", wraplength=990, justify="left")
        self.lbl_status.pack(fill="x", padx=18, pady=(2, 0))

        frame = tk.Frame(self.home, bg=BG)
        frame.pack(fill="both", expand=True, padx=12, pady=4)
        for row in (0, 1):
            frame.rowconfigure(row, weight=1, uniform="tile")
        for col in (0, 1, 2):
            frame.columnconfigure(col, weight=1, uniform="tile")
        self.create_tile(frame, "tempBoiler", "Vorlauftemperatur", 0, 0, "#ff9800", "setTemperature")
        self.create_tile(frame, "tempWater", "Warmwasser", 0, 1, "#29b6f6", "setWaterTemp")
        self.create_room_tile(frame, 0, 2)
        self.create_tile(frame, "tempOutside", "Außentemperatur", 1, 0, "#81c784")
        self.create_tile(frame, "tempExhaust", "Abgastemperatur", 1, 1, "#bdbdbd")
        self.create_tile(frame, "opTime", "Betriebszeit", 1, 2, "#ce93d8")

        bottom = tk.Frame(self.home, bg=BG, height=230)
        bottom.pack(fill="x", padx=12, pady=(3, 10))
        bottom.pack_propagate(False)
        left = tk.Frame(bottom, bg=BG)
        left.pack(side="left", fill="both", expand=True, padx=(0, 7))
        for col in (0, 1):
            left.columnconfigure(col, weight=1, uniform="mode")
        for r in (0, 1):
            left.rowconfigure(r, weight=1)
        self.mode_buttons = {}
        for r, c, key, title, action in (
                (0, 0, "auto", "Auto", lambda: self.send_ems_command("auto", hc=1)),
                (0, 1, "manual", "Man", lambda: self.send_ems_command("manual", hc=1)),
                (1, 0, "comfort", "Komfort", lambda: self.select_level("comfort")),
                (1, 1, "eco", "Eco", lambda: self.select_level("eco"))):
            btn = button(left, title, action, size=17)
            btn.grid(row=r, column=c, sticky="nsew", padx=3, pady=3)
            self.mode_buttons[key] = btn
            self.interactive_widgets.append(btn)
        auxiliary = tk.Frame(left, bg=BG)
        auxiliary.grid(row=2, column=0, columnspan=2, sticky="ew")
        b = button(auxiliary, "Temp. zurücksetzen",
                   lambda: self.send_ems_command("clear", hc=1), size=12)
        b.pack(side="left", fill="x", expand=True, padx=3, pady=(2,0), ipady=5)
        self.interactive_widgets.append(b)
        self.charge_btn = button(auxiliary, "Warmwasser", self.toggle_charge, size=12)
        self.charge_btn.pack(side="left", fill="x", expand=True, padx=3, pady=(2,0), ipady=5)
        self.interactive_widgets.append(self.charge_btn)
        nav = tk.Frame(left,bg=BG)
        nav.grid(row=3,column=0,columnspan=2,sticky="ew",pady=(6,0))
        self.nav_buttons=[]
        for title,action in (("Heizzeiten", self.show_editor),
                             ("WW-Zeiten", lambda:self.show_page("dhw")),
                             ("Heizkurve", lambda:self.show_page("curve"))):
            btn=button(nav,title,action,bg="#275b86",size=12)
            btn.pack(side="left",fill="x",expand=True,padx=3,ipady=6)
            self.nav_buttons.append(btn)
        self.schedule_btn=self.nav_buttons[0]

        right = tk.Frame(bottom, bg="#222526", width=515)
        right.pack(side="right", fill="y", padx=(7,0))
        right.pack_propagate(False)
        tk.Label(right, text="Reglerziel", font=("Arial", 11), bg="#222526", fg=MUTED).pack(anchor="w", padx=12, pady=(6,0))
        mode_bar = tk.Frame(right, bg="#222526")
        mode_bar.pack(fill="x", padx=12, pady=(2,2))
        for name, cmd in (("Temp. Auto", "temporary"), ("Komfort", "comfort"), ("Eco", "eco"), ("Man", "manual-temp")):
            rb = tk.Radiobutton(mode_bar, text=name, variable=self.selected_room_target, value=cmd,
                                indicatoron=False, font=("Arial", 11, "bold"), bg="#333739",
                                fg=TEXT, selectcolor=BLUE, activebackground="#64717b",
                                activeforeground="white", bd=3, relief="raised", offrelief="raised",
                                padx=6, pady=6)
            rb.pack(side="left", fill="x", expand=True, padx=2)
            self.interactive_widgets.append(rb)
        self.slider_room = self.create_slider(
            right, "Raumsollwert (°C)", 15.0, 25.0, 0.5, 20.0,
            lambda value: self.send_ems_command(self.selected_room_target.get(), hc=1, value=float(value)), True)
        self.slider_water = self.create_slider(
            right, "Warmwasser Soll (°C)", 40, 60, 1, 45,
            lambda value: self.send_ems_command("dhw-temp", value=int(float(value))), False)
        self.interactive_widgets.extend((self.slider_room, self.slider_water))

    def create_led(self, parent, key, title):
        box = tk.Frame(parent, bg="#222526")
        box.pack(side="left", padx=10)
        canvas = tk.Canvas(box, width=24, height=24, bg="#222526", highlightthickness=0)
        canvas.pack(side="left", padx=(0, 5))
        circle = canvas.create_oval(3,3,21,21, fill="#555555", outline="#777777", width=2)
        tk.Label(box, text=title, font=("Arial", 13, "bold"), bg="#222526", fg=TEXT).pack(side="left")
        self.leds[key] = canvas, circle

    def _card(self, parent, title, r, c, accent):
        card = tk.Frame(parent, bg=PANEL)
        card.grid(row=r, column=c, sticky="nsew", padx=5, pady=4)
        tk.Frame(card, bg=accent, height=4).pack(fill="x")
        tk.Label(card, text=title, font=("Arial", 14), bg=PANEL, fg=MUTED).pack(pady=(5,0))
        return card

    def create_tile(self, parent, key, title, r, c, accent, set_key=None):
        card = self._card(parent, title, r, c, accent)
        val = tk.Label(card, text="-- h" if key == "opTime" else "-- °C", font=("Arial", 26, "bold"), bg=PANEL, fg="#777777")
        val.pack(expand=True)
        self.value_labels[key] = val
        if set_key:
            soll = tk.Label(card, text="Soll: -- °C", font=("Arial", 12, "bold"), bg=PANEL, fg="#81c784")
            soll.pack(pady=(0, 0))
            self.soll_labels[set_key] = soll
            # Reserve one equal-height footer in all three temperature
            # tiles so the actual and target values align vertically.
            footer = tk.Frame(card, bg=PANEL)
            footer.pack(pady=(0, 4))
            next_label = tk.Label(footer, text="", height=1, font=("Arial", 10), bg=PANEL, fg=MUTED)
            switch_label = tk.Label(footer, text="", height=1, font=("Arial", 10), bg=PANEL, fg=MUTED)
            next_label.pack(side="left", padx=2)
            switch_label.pack(side="left", padx=2)
            return val, soll, next_label, switch_label

    def create_room_tile(self, parent, r, c):
        # Use exactly the same layout as flow and hot-water temperature.
        # The two schedule details share the footer rather than pushing
        # the temperature labels upwards.
        (self.lbl_room_ist, self.lbl_room_soll,
         self.lbl_room_next, self.lbl_room_switch) = self.create_tile(
            parent, "tempInside", "Raumtemperatur", r, c, "#aed581", "roomSetTemperature")

    def create_slider(self, parent, title, low, high, step, initial, cb, is_float):
        row = tk.Frame(parent, bg="#222526")
        row.pack(fill="x", expand=True, padx=12, pady=2)
        header = tk.Frame(row, bg="#222526")
        header.pack(fill="x")
        tk.Label(header, text=title, font=("Arial", 12, "bold"), bg="#222526", fg=TEXT).pack(side="left")
        fmt = "{:.1f} °C" if is_float else "{:.0f} °C"
        display = tk.Label(header, text=fmt.format(initial), font=("Arial", 13, "bold"), bg="#222526", fg="#4fc3f7")
        display.pack(side="right")
        scale = tk.Scale(row, from_=low, to=high, orient="horizontal", resolution=step,
                         showvalue=False, width=25, sliderlength=44, bg="#222526", fg="white",
                         troughcolor="#3a3f42", highlightthickness=0, bd=2,
                         command=lambda v: display.configure(text=fmt.format(float(v))))
        scale.set(initial)
        scale.pack(fill="x", pady=(1,0))
        scale.bind("<ButtonRelease-1>", lambda e: cb(scale.get()) if str(scale["state"]) != "disabled" else None)
        return scale

    def describe(self, result):
        status = str(result.get("status", "UNKNOWN"))
        message = STATUS_MESSAGES.get(status, "Unbekannter Status: " + status)
        detail = result.get("error")
        return message + (f" ({detail})" if detail else "")

    def home_status(self, message, color=MUTED):
        self.lbl_status.configure(text=message, fg=color)

    def set_controls(self):
        free = self.active_tx is None and not self.main_busy and not any(p.busy for p in self.pages.values())
        enabled = self.connected and free
        for widget in self.interactive_widgets:
            widget.configure(state="normal" if enabled else "disabled")
        for widget in self.nav_buttons:
            widget.configure(state="normal" if free else "disabled")
        if self.page in self.pages:
            self.pages[self.page].refresh()

    def request(self, command, callback, timeout=None, **params):
        """One shared request dispatcher, only used in the Tk thread."""
        if self.active_tx is not None:
            callback({"status": "BUSY"})
            return
        if not self.connected:
            callback({"status": "NOT_CONNECTED"})
            return
        payload = dict(params, id=uuid.uuid4().hex, command=command)
        deadline = time.monotonic() + (CMD_TIMEOUT_SEC if timeout is None else timeout)
        self.active_tx = dict(id=payload["id"], session=self.session, deadline=deadline,
                              callback=callback, command=command)
        self.set_controls()
        self.transport.send(payload, self.session, deadline)

    def _complete(self, response):
        if self.active_tx is None:
            return
        tx = self.active_tx
        self.active_tx = None
        # The next request in a chained operation may be issued immediately.
        tx["callback"](response)
        self.set_controls()

    def poll_events(self):
        if self.closing:
            return
        # Schedule first so modal touch confirmation dialogs still process
        # network events and detect disconnects in their nested Tk event loop.
        self.root.after(50, self.poll_events)
        for _ in range(500):
            try:
                event = self.events.get_nowait()
            except queue.Empty:
                break
            kind = event[0]
            if kind == "state":
                _, connected, session, message = event
                if connected:
                    self.connected, self.session = True, session
                    self.connection_label.configure(text="OFFLINE" if self.args.offline else "MQTT verbunden", fg=YELLOW if self.args.offline else GREEN)
                    self.home_status(message, GREEN)
                    self.last_hc_refresh = -float("inf")
                    self.last_charge_refresh = -float("inf")
                elif self.session is None or session is None or session == self.session:
                    self.connected, self.session = False, None
                    self.level_temps = (None,None)
                    for entry in self.telemetry.values():
                        entry["ts"] = 0.0
                    self.connection_label.configure(text="MQTT getrennt", fg=RED)
                    self.home_status(message, RED)
                    self.editor.active = None
                    self.dhw_editor.active = None
                    self.charge_state = None
                    if self.active_tx:
                        self._complete({"status": "DISCONNECTED"})
                self.set_controls()
                if connected and self.page in ("editor","dhw"):
                    self.pages[self.page].recover_after_reconnect()
            elif kind == "telemetry":
                _, token, topic, raw = event
                if not self.connected or token != self.session:
                    continue
                try:
                    val = float(raw)
                    if math.isfinite(val) and topic in self.by_topic:
                        self.telemetry[self.by_topic[topic]] = dict(value=val, ts=time.monotonic())
                except ValueError:
                    pass
            elif kind == "result":
                _, token, req_id, raw = event
                if not self.active_tx or token != self.active_tx["session"] or req_id != self.active_tx["id"]:
                    continue
                try:
                    result = json.loads(raw)
                    if (not isinstance(result, dict) or result.get("id", req_id) != req_id
                            or type(result.get("status")) is not str):
                        raise ValueError("Format/ID")
                except (ValueError, TypeError):
                    result = {"status": "INVALID_RESPONSE"}
                self._complete(result)
            elif kind == "send_error":
                _, token, req_id, err = event
                if self.active_tx and token == self.active_tx["session"] and req_id == self.active_tx["id"]:
                    self._complete({"status": "SEND_ERROR", "error": err})
        if self.active_tx and time.monotonic() >= self.active_tx["deadline"]:
            self._complete({"status": "TIMEOUT"})
        # Refresh level temperatures occasionally, not during any editor operation.
        if (self.connected and self.page == "home" and not self.active_tx and not self.main_busy
                and time.monotonic() - self.last_hc_refresh >= 60):
            self.refresh_levels()
        elif (self.connected and self.page=="home" and not self.active_tx and not self.main_busy
              and time.monotonic()-self.last_charge_refresh>=20):
            self.refresh_charge()

    def charge_read(self,result):
        try:
            d=response_data(result,"0x031D",4)
            self.charge_state=d[0] if d[0] in (0,1) else None
        except ValueError:
            self.charge_state=None
        self.last_charge_refresh=time.monotonic()
        return self.charge_state

    def refresh_charge(self):
        self.last_charge_refresh=time.monotonic()
        self.request("dhw-status-read",self.charge_read,timeout=35)

    def toggle_charge(self):
        if self.active_tx or self.main_busy:return
        self.main_busy=True
        self.home_status("Warmwasserstatus lesen …")
        def read(result):
            state=self.charge_read(result)
            if state is None:
                self.main_busy=False;self.home_status("Einmalladestatus unbekannt — nichts geschrieben.",RED);self.set_controls();return
            desired=1-state
            what="Warmwasser-Einmalladung starten?" if desired else "Laufende Einmalladung beenden?"
            if not touch_confirm(self.root,"Warmwasser",what,"Starten" if desired else "Beenden"):
                self.main_busy=False;self.set_controls();return
            def written(r):
                # Native RC310 timer remains in charge. Read real status again,
                # including after a mismatch. Never resend the write automatically.
                self.home_status(self.describe(r),GREEN if r.get("status") in ("VERIFIED","ALREADY") else YELLOW)
                def checked(res):
                    actual=self.charge_read(res);self.main_busy=False
                    ok=r.get("status") in ("VERIFIED","ALREADY") and actual==desired
                    self.home_status(("Einmalladung aktiv" if desired else "Einmalladung beendet") if ok
                                     else "Einmalladung nicht sicher bestätigt: "+self.describe(r),GREEN if ok else RED)
                    self.set_controls()
                self.request("dhw-status-read",checked,timeout=35)
            self.request("dhw-charge",written,timeout=120,value=desired)
        self.request("dhw-status-read",read,timeout=35)

    def read_levels(self, result):
        data = result.get("data")
        if result.get("status") != "READ" or not byte_array(data) or len(data) < 5:
            return False
        values = (data[2] / 2.0, data[4] / 2.0)
        if not all(5 <= val <= 30 for val in values):
            return False
        self.level_temps = values
        return True

    def refresh_levels(self, callback=None):
        self.last_hc_refresh = time.monotonic()
        def received(result):
            ok = self.read_levels(result)
            if not ok:
                self.level_temps = (None, None)
            if callback:
                callback(result, ok)
            if self.page == "editor":
                self.editor.refresh()
        self.request("hc", received, hc=1)

    def send_ems_command(self, command, **params):
        if self.active_tx or self.main_busy or self.editor.busy:
            return
        self.main_busy = True
        self.home_status(f"Sende {command} …", "#4fc3f7")
        def done(result):
            self.main_busy = False
            ok = result.get("status") == "VERIFIED"
            self.home_status(self.describe(result), GREEN if ok else YELLOW)
            if command in ("comfort", "eco") and ok:
                self.last_hc_refresh = -float("inf")
        self.request(command, done, **params)

    def select_level(self, which):
        """Switch to the configured level temperature while preserving Auto/Man.
        In auto, use the existing temporary override until the next switch;
        in manual, change the existing manual setpoint.
        """
        if self.active_tx or self.main_busy or self.editor.busy:
            return
        self.main_busy = True
        self.home_status("Lese Komfort-/Eco-Temperatur und Betriebsart …", "#4fc3f7")

        def received(result, ok):
            raw = result.get("data") if ok else None
            if not ok or not raw or raw[0] not in (0,255):
                self.main_busy = False
                self.home_status("Betriebsart/Solltemperatur nicht sicher ermittelbar; nichts geschrieben.", RED)
                return
            value = self.level_temps[0 if which == "comfort" else 1]
            # Reject unknown sentinel/implausible values instead of sending them.
            if not 5.0 <= value <= 30.0:
                self.main_busy = False
                self.home_status("Hinterlegte Solltemperatur ungültig; nichts geschrieben.", RED)
                return
            cmd = "temporary" if raw[0] == 255 else "manual-temp"
            self.home_status(f"{'Komfort' if which == 'comfort' else 'Eco'}: {value:g} °C …", "#4fc3f7")
            def written(response):
                self.main_busy = False
                self.home_status(self.describe(response), GREEN if response.get("status") == "VERIFIED" else YELLOW)
            self.request(cmd, written, hc=1, value=value)
        self.refresh_levels(received)

    def is_fresh(self, key, now):
        data = self.telemetry[key]
        return self.connected and data["value"] is not None and (now-data["ts"]) <= STALE_TIMEOUT_SEC

    def refresh_ui_loop(self):
        if self.closing:
            return
        now = time.monotonic()
        for key, (canvas, circle) in self.leds.items():
            fresh = self.is_fresh(key, now)
            if not fresh:
                fill, outline = "#555555", "#777777"
            elif self.telemetry[key]["value"] > 0:
                fill, outline = "#00e676", "#ffffff"
            else:
                fill, outline = "#263238", "#455a64"
            canvas.itemconfig(circle, fill=fill, outline=outline)
        for key, lbl in self.value_labels.items():
            val = self.telemetry[key]["value"]
            text = "-- h" if key == "opTime" else "-- °C"
            if val is not None:
                text = f"{int(val)//60} h" if key == "opTime" else f"{val:.1f} °C"
            lbl.configure(text=text, fg=TEXT if self.is_fresh(key, now) else "#777777")
        for key, lbl in self.soll_labels.items():
            val = self.telemetry[key]["value"]
            lbl.configure(text=f"Soll: {val:.1f} °C" if val is not None else "Soll: -- °C",
                          fg="#81c784" if self.is_fresh(key, now) else "#777777")
        auto_val = self.telemetry["autoMode"]["value"]
        mode_known = self.is_fresh("autoMode", now) and auto_val in (0,1)
        is_auto = mode_known and auto_val == 1
        self.lbl_room_next.configure(text="")
        self.lbl_room_switch.configure(text="")
        if is_auto:
            next_val = self.telemetry["roomNextTemperature"]["value"]
            if next_val is not None:
                self.lbl_room_next.configure(text=f"Nächster: {next_val:.1f} °C",
                                             fg=MUTED if self.is_fresh("roomNextTemperature", now) else "#777777")
            switch = self.telemetry["roomNextSwitch"]["value"]
            if SHOW_NEXT_SWITCH_TIME and switch is not None:
                hrs, mins = divmod(max(0,int(round(switch))), 60)
                self.lbl_room_switch.configure(text=f"Wechsel in {hrs} h {mins:02d} min",
                                              fg=MUTED if self.is_fresh("roomNextSwitch", now) else "#777777")
        comfort, eco = self.level_temps
        target = self.telemetry["roomSetTemperature"]["value"]
        distinct = comfort is not None and eco is not None and comfort != eco
        known_level = distinct and self.is_fresh("roomSetTemperature", now)
        states = dict(auto=mode_known and is_auto, manual=mode_known and not is_auto,
                      comfort=known_level and abs(target-comfort) < 0.05,
                      eco=known_level and abs(target-eco) < 0.05)
        for key, btn in self.mode_buttons.items():
            known = mode_known if key in ("auto","manual") else known_level
            on = states[key]
            color = {"auto":"#2e7d32","manual":"#e36d15","comfort":"#d67c24","eco":"#1976b9"}[key]
            btn.configure(relief="sunken" if on else "raised",
                          bg=color if on else "#3e464b" if known else "#303438")
        hot=self.charge_state==1 and self.connected and now-self.last_charge_refresh<=50
        self.charge_btn.configure(text="Warmwasser • aktiv" if hot else "Warmwasser",
                                  bg="#226640" if hot else "#3e464b",
                                  relief="sunken" if hot else "raised")
        self.root.after(500, self.refresh_ui_loop)

    def show_editor(self):
        self.show_page("editor")

    def show_page(self,name):
        if self.active_tx or self.main_busy or any(p.busy for p in self.pages.values()):return
        self.page=name
        self.home.pack_forget()
        for p in self.pages.values():p.pack_forget()
        page=self.pages[name]
        page.pack(fill="both",expand=True)
        if name in ("editor","dhw") and self.connected and page.pending_recovery:
            page.recover_after_reconnect()
        else:page.shown()

    def show_dashboard(self):
        for p in self.pages.values():p.pack_forget()
        self.home.pack(fill="both",expand=True)
        self.page="home"
        self.set_controls()

    def escape(self,event=None):
        if self.page in self.pages:self.pages[self.page].back()
        else:self.close()

    def close(self):
        if self.active_tx or any(p.busy for p in self.pages.values()) or self.main_busy:
            self.home_status("Bitte laufenden Auftrag abwarten.",YELLOW);return
        if any(self.editor.dirty(p) for p in (1,2)) or self.dhw_editor.dirty() or self.curve_editor.dirty():
            if not touch_confirm(self.root,"Beenden","Ungespeicherte lokale Änderungen gehen verloren. Beenden?","Beenden"):return
        self.closing=True
        self.transport.close()
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--offline", action="store_true", help="Keine MQTT-Verbindung, nur lokale Simulation")
    parser.add_argument("--windowed", action="store_true", help="Fenstermodus statt Vollbild")
    parser.add_argument("--broker", default=BROKER)
    parser.add_argument("--port", type=int, default=PORT)
    parser.add_argument("--schedule-timeout", type=float, default=SCHEDULE_TIMEOUT_SEC,
                        help="Timeout für vollständige Wochenprogrammanfragen in Sekunden")
    args = parser.parse_args()
    if not math.isfinite(args.schedule_timeout) or args.schedule_timeout <= 0:
        parser.error("--schedule-timeout muss > 0 sein")
    root = tk.Tk()
    HeizungDashboard(root, args)
    root.mainloop()


if __name__ == "__main__":
    main()
