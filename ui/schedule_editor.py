"""Touch-oriented RC310 weekly schedule page."""
import tkinter as tk
from tkinter import ttk

from schedule_model import (
    DAYS, LEVELS, SLOTS, EMPTY, MAX_TICK, ScheduleError, parse_program, byte_array,
    pair, valid_day, change_tick, toggle_level, clear_slot, add_point, copy_day,
    copy_week, intervals, plan_changes, same_schedule, verified_step, format_tick,
)

BG = "#181a1b"
PANEL = "#25282a"
TEXT = "#f0f0f0"
MUTED = "#b0b0b0"
BLUE = "#1976b9"
ORANGE = "#e98a27"
YELLOW = "#ffca62"
GREEN = "#69dba0"
RED = "#ff867c"
UNKNOWN = "#70777d"


def button(parent, text, cmd, bg="#3e464b", size=13, **kwargs):
    return tk.Button(parent, text=text, command=cmd, bg=bg, fg="white",
                     activebackground="#64717b", activeforeground="white",
                     disabledforeground="#888888", font=("Arial", size, "bold"),
                     relief="raised", bd=3, highlightthickness=0, **kwargs)


def label(parent, text="", size=13, fg=TEXT, bg=PANEL, **kwargs):
    return tk.Label(parent, text=text, font=("Arial", size), fg=fg, bg=bg, **kwargs)


def touch_confirm(parent, title, words, yes="Bestätigen"):
    win = tk.Toplevel(parent)
    win.title(title)
    win.transient(parent.winfo_toplevel())
    win.configure(bg=PANEL)
    win.resizable(False, False)
    result = False
    label(win, title, 18, fg=YELLOW).pack(fill="x", padx=20, pady=15)
    label(win, words, 15, wraplength=560, justify="left").pack(fill="both", padx=24, pady=8)
    bar = tk.Frame(win, bg=PANEL)
    bar.pack(fill="x", padx=16, pady=20)

    def done(value):
        nonlocal result
        result = value
        win.destroy()

    button(bar, "Abbrechen", lambda: done(False), size=16, pady=12).pack(side="left", fill="x", expand=True, padx=4)
    button(bar, yes, lambda: done(True), bg=BLUE, size=16, pady=12).pack(side="right", fill="x", expand=True, padx=4)
    win.protocol("WM_DELETE_WINDOW", lambda: done(False))
    win.bind("<Escape>", lambda e: done(False))
    win.update_idletasks()
    top = parent.winfo_toplevel()
    x = top.winfo_rootx() + (top.winfo_width() - win.winfo_reqwidth()) // 2
    y = top.winfo_rooty() + (top.winfo_height() - win.winfo_reqheight()) // 2
    win.geometry(f"+{max(0,x)}+{max(0,y)}")
    win.grab_set()
    win.wait_window()
    return result


class ScheduleEditor(tk.Frame):
    def __init__(self, app):
        super().__init__(app.root, bg=BG)
        self.app = app
        self.program = 1
        self.day = 0
        self.active = None
        self.original = {}
        self.work = {}
        self.formats = {}
        self.uncertain = set()
        self.conflicts = set()
        self.pending_recovery = None
        self.busy = False
        self.status_text, self.status_color = "Zeitprogramme noch nicht geladen", MUTED
        self._build()

    def _build(self):
        top = tk.Frame(self, bg=BG)
        top.pack(fill="x", padx=10, pady=(8, 4))
        self.heading = label(top, "Zeitprogramme", 20, bg=BG)
        self.heading.pack(side="left", padx=(0, 12))
        self.program_buttons = {}
        for n in (1, 2):
            b = button(top, f"Programm {n}", lambda p=n: self.select_program(p), width=12)
            b.pack(side="left", padx=3, ipady=5)
            self.program_buttons[n] = b
        self.active_label = label(top, "Aktiv: —", 14, fg=GREEN, bg=BG)
        self.active_label.pack(side="left", padx=8)
        self.activate_btn = button(top, "Programm aktivieren", self.activate, bg="#365e47")
        self.activate_btn.pack(side="right", padx=2, ipady=5)

        middle = tk.Frame(self, bg=BG)
        middle.pack(fill="both", expand=True, padx=10, pady=4)
        middle.columnconfigure(0, weight=5, minsize=490)
        middle.columnconfigure(1, weight=4, minsize=440)
        middle.rowconfigure(0, weight=1)
        left = tk.Frame(middle, bg=PANEL)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, 4))
        right = tk.Frame(middle, bg=PANEL)
        right.grid(row=0, column=1, sticky="nsew", padx=(4, 0))

        legend = tk.Frame(left, bg=PANEL)
        legend.pack(fill="x", padx=8, pady=(5, 0))
        self.comfort_label = label(legend, "■ Komfort", 12, fg=ORANGE)
        self.comfort_label.pack(side="left", padx=3)
        self.eco_label = label(legend, "■ Eco", 12, fg="#59b9ff")
        self.eco_label.pack(side="left", padx=10)
        label(legend, "■ unbekannt", 11, fg=MUTED).pack(side="left")
        self.graph = tk.Canvas(left, bg=PANEL, highlightthickness=0, height=324, width=480)
        self.graph.pack(fill="both", expand=True, padx=4, pady=2)
        self.graph.bind("<Configure>", lambda e: self.draw_graph())
        self.graph.bind("<Button-1>", self.graph_tap)
        self.copy_week_btn = button(left, "Woche ins andere Programm kopieren", self.copy_whole, size=12)
        self.copy_week_btn.pack(fill="x", padx=8, pady=(2, 8), ipady=5)

        self.day_label = label(right, "Montag", 18)
        self.day_label.pack(pady=(5, 1))
        cols = tk.Frame(right, bg=PANEL)
        cols.pack(fill="both", expand=True, padx=7, pady=4)
        for c, w in enumerate((0, 0, 1, 0, 2, 0)):
            cols.columnconfigure(c, weight=w)
        self.slot_widgets = []
        for s in range(SLOTS):
            cols.rowconfigure(s, weight=1, minsize=44)
            no = label(cols, str(s+1), 12, fg=MUTED, width=2)
            minus = button(cols, "−", lambda i=s: self.modify("minus", i), width=3, size=17)
            time_label = label(cols, "—", 16, width=6)
            plus = button(cols, "+", lambda i=s: self.modify("plus", i), width=3, size=17)
            lev = button(cols, "—", lambda i=s: self.modify("level", i), width=8, size=12)
            delete = button(cols, "×", lambda i=s: self.modify("clear", i), bg="#673d3d", width=3, size=17)
            for c, wdg in enumerate((no, minus, time_label, plus, lev, delete)):
                wdg.grid(row=s, column=c, sticky="nsew", padx=2, pady=2)
            self.slot_widgets.append((minus, time_label, plus, lev, delete))
        daybar = tk.Frame(right, bg=PANEL)
        daybar.pack(fill="x", padx=7, pady=(0, 8))
        self.add_btn = button(daybar, "+ Schaltpunkt", self.add, bg="#365e47", size=12)
        self.add_btn.pack(side="left", fill="x", expand=True, padx=2, ipady=6)
        self.copy_day_btn = button(daybar, "Tag kopieren", self.copy_days, size=12)
        self.copy_day_btn.pack(side="left", fill="x", expand=True, padx=2, ipady=6)

        status = tk.Frame(self, bg=BG)
        status.pack(fill="x", padx=12, pady=(3, 0))
        self.status_label = label(status, self.status_text, 12, fg=MUTED, bg=BG,
                                  anchor="w", wraplength=730, justify="left")
        self.status_label.pack(side="left", fill="x", expand=True)
        self.progress = ttk.Progressbar(status, mode="determinate", length=150, maximum=1)
        self.progress.pack(side="right", padx=4)
        footer = tk.Frame(self, bg=BG)
        footer.pack(fill="x", padx=10, pady=(4, 8))
        self.save_btn = button(footer, "Speichern", self.save, bg="#226640", size=15)
        self.discard_btn = button(footer, "Verwerfen", self.discard, size=15)
        self.reload_btn = button(footer, "Neu laden", self.reload, size=15)
        self.back_btn = button(footer, "Zurück", self.back, size=15)
        for w in (self.save_btn, self.discard_btn, self.reload_btn, self.back_btn):
            w.pack(side="left", fill="x", expand=True, padx=3, ipady=7)
        self.refresh()

    def shown(self):
        self.refresh()
        self.begin("Aktives Wochenprogramm ermitteln …")
        def levels_read(_result, _ok):
            self.app.request("program-read", self._on_open_info, hc=1)
        self.app.refresh_levels(levels_read)

    def _metadata(self, result):
        if (result.get("status") != "READ" or type(result.get("active_program")) is not int
                or result["active_program"] not in (1, 2)
                or type(result.get("format")) is not int
                or result.get("hc", 1) != 1):
            raise ScheduleError("Aktives Programm nicht ermittelbar: " + self.app.describe(result))
        self.active = result["active_program"]

    def _on_open_info(self, result):
        try:
            self._metadata(result)
        except ScheduleError as exc:
            self.active = None
            self.finish(str(exc), RED)
            return
        if not self.original and not self.work:
            self.program = self.active
        # Always load live on first visit. On subsequent visits preserve drafts.
        if self.program not in self.original or not self.dirty(self.program):
            self._read(self.program, self._loaded)
        else:
            self.finish("Lokale Änderungen bleiben erhalten.", YELLOW)

    def begin(self, message, maximum=1, value=0):
        self.busy = True
        self.set_status(message, TEXT)
        self.progress.configure(maximum=max(1, maximum), value=value)
        self.refresh()

    def finish(self, message, color=MUTED):
        self.busy = False
        self.set_status(message, color)
        self.progress.configure(maximum=1, value=0)
        self.refresh()

    def set_status(self, message, color=MUTED):
        self.status_text, self.status_color = message, color
        self.status_label.configure(text=message, fg=color)

    def dirty(self, p=None):
        p = self.program if p is None else p
        return p in self.original and p in self.work and not same_schedule(self.original[p], self.work[p])

    def editable(self, p=None):
        p = self.program if p is None else p
        return (p in self.work and self.formats.get(p) == 1
                and p not in self.uncertain and p not in self.conflicts
                and all(valid_day(self.work[p], d) for d in range(7)))

    def refresh(self):
        connected = self.app.connected
        free = not self.busy and self.app.active_tx is None
        editable = self.editable() and free
        for p, btn in self.program_buttons.items():
            suffix = (" *" if self.dirty(p) else "") + (" !" if p in self.uncertain or p in self.conflicts else "")
            btn.configure(text=f"Programm {p}{suffix}", relief="sunken" if self.program == p else "raised",
                          bg=BLUE if self.program == p else "#3e464b",
                          state="normal" if free else "disabled")
        self.active_label.configure(text=f"Aktiv: {self.active if self.active is not None else '—'}")
        for w, enabled in ((self.activate_btn, editable and connected and self.active != self.program and not self.dirty()),
                           (self.save_btn, editable and connected and self.dirty()),
                           (self.discard_btn, free and self.dirty()),
                           (self.reload_btn, free and connected),
                           (self.back_btn, free),
                           (self.copy_week_btn, editable),
                           (self.copy_day_btn, editable),
                           (self.add_btn, editable and any(pair(self.work[self.program], self.day, s)[1] == EMPTY for s in range(SLOTS)))):
            w.configure(state="normal" if enabled else "disabled")
        self.copy_week_btn.configure(text=f"Woche → Programm {3-self.program} kopieren")
        self.day_label.configure(text=DAYS[self.day] + ("  •  lokal geändert" if self.dirty() else ""))
        for s, (minus, time_label, plus, lev, delete) in enumerate(self.slot_widgets):
            data = self.work.get(self.program)
            level, tick = pair(data, self.day, s) if data is not None and self.formats.get(self.program) == 1 else (0, EMPTY)
            good = editable and tick != EMPTY and level in LEVELS
            time_label.configure(text=format_tick(tick), fg=TEXT if tick != EMPTY else MUTED)
            lev.configure(text=(LEVELS.get(level, f"Code {level}") if tick != EMPTY else "—"),
                          bg=(ORANGE if level == 3 else BLUE if level == 1 else UNKNOWN) if tick != EMPTY else "#3e464b",
                          fg="#ffffff")
            for w in (minus, plus, lev, delete):
                w.configure(state="normal" if good else "disabled")
            if good:
                for w, delta in ((minus, -1), (plus, 1)):
                    try:
                        change_tick(data, self.day, s, delta)
                    except ScheduleError:
                        w.configure(state="disabled")
        comfort, eco = self.app.level_temps
        self.comfort_label.configure(text="■ Komfort" + (f" {comfort:g}°" if comfort is not None else ""))
        self.eco_label.configure(text="■ Eco" + (f" {eco:g}°" if eco is not None else ""))
        self.draw_graph()

    def draw_graph(self):
        g = self.graph
        g.delete("all")
        width, height = max(300, g.winfo_width()), max(200, g.winfo_height())
        x0, x1, top, bottom = 54, width-14, 25, height-4
        row_h = (bottom-top)/7.0
        self.graph_bounds = (top, row_h)
        for tick in range(0,97,16):
            x = x0 + (x1-x0)*tick/96
            g.create_text(x, 12, text=f"{tick//4:02d}", fill=MUTED, font=("Arial", 10))
        data = self.work.get(self.program)
        for d in range(7):
            y1, y2 = top+d*row_h+4, top+(d+1)*row_h-4
            if d == self.day:
                g.create_rectangle(1, y1-2, width-2, y2+2, outline="#edf5fc", width=2)
            g.create_text(26, (y1+y2)/2, text=DAYS[d][:2], fill=TEXT, font=("Arial", 13, "bold"))
            bars = (intervals(data, d) if data is not None and self.formats.get(self.program) == 1
                    else [(0,96,None)])
            for start, end, level in bars:
                xs = x0+(x1-x0)*start/96
                xe = x0+(x1-x0)*end/96
                g.create_rectangle(xs, y1, xe, y2, fill={1: BLUE, 3: ORANGE}.get(level, UNKNOWN), outline="")
            for tick in range(0,97,16):
                x = x0+(x1-x0)*tick/96
                g.create_line(x, y1, x, y2, fill="#293239")
        if data is not None and self.formats.get(self.program) != 1:
            g.create_text((x0+x1)/2, height/2, text="Format nicht bearbeitbar", fill=TEXT,
                          font=("Arial", 15,"bold"))

    def graph_tap(self, event):
        if self.busy:
            return
        top, row_h = self.graph_bounds
        day = int((event.y-top)//row_h)
        if 0 <= day < 7:
            self.day = day
            self.refresh()

    def select_program(self, p):
        if self.busy or self.app.active_tx:
            return
        self.program = p
        if p in self.work:
            self.set_status("Lokale Änderungen – noch nicht gespeichert" if self.dirty() else
                            "Programm ausgewählt (nicht aktiviert)", YELLOW if self.dirty() else MUTED)
            if p in self.uncertain or p in self.conflicts:
                self.set_status("Stand unklar oder extern geändert – bitte Neu laden", RED)
            self.refresh()
        else:
            self.begin(f"Programm {p} laden …")
            self._read(p, self._loaded)

    def _read(self, p, callback):
        self.app.request("schedule-read", lambda res: callback(p, res),
                         timeout=self.app.schedule_timeout, hc=1, program=p)

    def _accept(self, p, response):
        fmt, active, data = parse_program(response, p)
        self.active = active
        self.formats[p], self.original[p], self.work[p] = fmt, list(data), list(data)
        self.uncertain.discard(p)
        self.conflicts.discard(p)
        if self.pending_recovery and self.pending_recovery[0] == p:
            self.pending_recovery = None
        return fmt

    def _loaded(self, p, response):
        try:
            fmt = self._accept(p, response)
            if fmt != 1:
                self.finish(f"Programm {p}: Format {fmt}; Bearbeitung gesperrt.", YELLOW)
            elif not self.editable(p):
                self.finish(f"Programm {p}: ungültige Schaltzeit-Reihenfolge; nur Ansicht.", RED)
            else:
                self.finish(f"Programm {p} vollständig geladen.", GREEN)
        except ScheduleError as exc:
            self.finish(f"Programm {p}: {exc}", RED)

    def reload(self):
        if self.busy:
            return
        if self.dirty() and not touch_confirm(self, "Neu laden", "Lokale Änderungen dieses Programms gehen verloren, wenn die neue Abfrage gelingt.", "Neu laden"):
            return
        self.begin(f"Programm {self.program} neu laden …")
        self._read(self.program, self._loaded)

    def _local(self, data):
        self.work[self.program] = data
        self.set_status("Nur lokal geändert. Mit Speichern zur Anlage übertragen." if self.dirty() else "Keine lokalen Änderungen.",
                        YELLOW if self.dirty() else MUTED)
        self.refresh()

    def modify(self, action, s):
        if self.busy or not self.editable():
            return
        data = self.work[self.program]
        try:
            if action == "clear":
                result = clear_slot(data, self.day, s)
            elif action == "level":
                result = toggle_level(data, self.day, s)
            else:
                result = change_tick(data, self.day, s, 1 if action == "plus" else -1)
            self._local(result)
        except ScheduleError as exc:
            self.set_status(str(exc), RED)

    def add(self):
        if self.busy or not self.editable():
            return
        try:
            self._local(add_point(self.work[self.program], self.day))
        except ScheduleError as exc:
            self.set_status(str(exc), RED)

    def copy_days(self):
        if not self.editable() or self.busy:
            return
        win = tk.Toplevel(self)
        win.title("Tag kopieren")
        win.transient(self.app.root)
        win.configure(bg=PANEL)
        selected = [tk.BooleanVar(win, value=False) for _ in DAYS]
        label(win, f"{DAYS[self.day]} kopieren nach …", 18).pack(padx=18, pady=10)
        days = tk.Frame(win, bg=PANEL)
        days.pack(fill="x", padx=12)
        for i, d in enumerate(DAYS):
            b = tk.Checkbutton(days, text=d, variable=selected[i], indicatoron=False,
                               font=("Arial", 14, "bold"), bg="#3e464b", fg="white",
                               selectcolor=BLUE, activebackground=BLUE, bd=3, pady=9,
                               state="disabled" if i == self.day else "normal")
            b.grid(row=i//2, column=i%2, sticky="nsew", padx=3, pady=3)
        days.columnconfigure(0, weight=1)
        days.columnconfigure(1, weight=1)
        presets = tk.Frame(win, bg=PANEL)
        presets.pack(fill="x", padx=12, pady=5)

        def preset(indices):
            for i, v in enumerate(selected):
                v.set(i in indices and i != self.day)

        for name, ids in (("Mo–Fr", range(5)), ("Sa–So", (5,6)), ("Alle", range(7))):
            button(presets, name, lambda x=ids: preset(x)).pack(side="left", expand=True, fill="x", padx=3, ipady=6)

        def apply():
            choice = [d for d, v in enumerate(selected) if v.get() and d != self.day]
            if not choice:
                win.destroy()
                return
            try:
                source = self.work[self.program]
                result = list(source)
                for d in choice:
                    result = copy_day(source, self.day, result, d)
                self._local(result)
            except ScheduleError as exc:
                self.set_status(str(exc), RED)
            win.destroy()

        bar = tk.Frame(win, bg=PANEL)
        bar.pack(fill="x", padx=12, pady=(6, 12))
        button(bar, "Abbrechen", win.destroy, size=15).pack(side="left", expand=True, fill="x", padx=3, ipady=8)
        button(bar, "Kopieren", apply, bg=BLUE, size=15).pack(side="left", expand=True, fill="x", padx=3, ipady=8)
        win.bind("<Escape>", lambda e: win.destroy())
        win.update_idletasks()
        win.geometry(f"+{max(0,(self.app.root.winfo_width()-win.winfo_reqwidth())//2+self.app.root.winfo_rootx())}+{max(0,(self.app.root.winfo_height()-win.winfo_reqheight())//2+self.app.root.winfo_rooty())}")
        win.grab_set()

    def copy_whole(self):
        if not self.editable() or self.busy:
            return
        src, dest = self.program, 3-self.program
        if not touch_confirm(self, "Woche kopieren", f"Programm {src} in Programm {dest} kopieren? Das Ziel wird nur lokal ersetzt, auch wenn dort schon Änderungen vorliegen.", "Kopieren"):
            return
        if dest in self.uncertain or dest in self.conflicts:
            self.set_status(f"Programm {dest} zuerst neu laden", RED)
            return
        if dest not in self.work:
            self.begin(f"Zielprogramm {dest} lesen …")
            def loaded(p, response):
                try:
                    self._accept(p, response)
                    self._copy_whole_apply(src, dest)
                except ScheduleError as exc:
                    self.finish(str(exc), RED)
            self._read(dest, loaded)
        else:
            self._copy_whole_apply(src, dest)

    def _copy_whole_apply(self, src, dest):
        try:
            if not self.editable(src) or not self.editable(dest):
                raise ScheduleError("Beide Programme müssen vollständig und Format 1 sein")
            self.work[dest] = copy_week(self.work[src], self.work[dest])
            self.program = dest
            self.finish(f"Programm {dest}: Kopie lokal erstellt – Speichern nicht vergessen.", YELLOW)
        except ScheduleError as exc:
            self.finish(str(exc), RED)

    def discard(self):
        if self.busy or not self.dirty():
            return
        if touch_confirm(self, "Verwerfen", "Nur die lokalen Änderungen dieses Programms verwerfen?", "Verwerfen"):
            self.work[self.program] = list(self.original[self.program])
            self.set_status("Lokale Änderungen verworfen." if self.program not in self.uncertain | self.conflicts
                            else "Lokale Änderungen verworfen. Anlagenstand unklar – Neu laden.", MUTED)
            self.refresh()

    def back(self):
        if self.busy:
            return
        if any(self.dirty(p) for p in (1,2)) and not touch_confirm(
                self, "Zurück zur Hauptseite", "Lokale Änderungen bleiben erhalten, werden aber nicht zur Anlage übertragen.", "Zurück"):
            return
        self.app.show_dashboard()

    def activate(self):
        if self.busy or not self.editable() or self.dirty():
            return
        p = self.program
        if not touch_confirm(self, "Zeitprogramm aktivieren", f"Programm {p} am RC310 aktivieren? Dies kann den Heizbetrieb ändern.", "Aktivieren"):
            return
        self.begin(f"Programm {p} aktivieren …")
        # Fresh read confirms selected program is still supported.
        def before(p, response):
            try:
                fmt, active, actual = parse_program(response, p)
                self.active = active
                if fmt != 1 or actual != self.original[p]:
                    self.conflicts.add(p)
                    raise ScheduleError("Programm extern geändert – bitte Neu laden")
                if active == p:
                    self.finish(f"Programm {p} ist bereits aktiv.", GREEN)
                    return
            except ScheduleError as exc:
                self.finish(str(exc), RED)
                return
            def written(res):
                verified = (res.get("status") == "VERIFIED" and res.get("ack") is True
                            and res.get("program") == p and res.get("active_program") == p
                            and res.get("data") == [p])
                self.set_status("Aktives Programm rücklesen …", TEXT)
                def checked(result):
                    try:
                        self._metadata(result)
                        if verified and self.active == p:
                            self.finish(f"Programm {p} ist aktiv und rückgelesen.", GREEN)
                        else:
                            self.finish(f"Aktiv: {self.active}. Schreibantwort: {self.app.describe(res)}; Aktivierung nicht bestätigt.", YELLOW)
                    except ScheduleError as exc:
                        self.active = None
                        self.finish(f"Aktivierung nicht sicher bestätigt: {exc}", RED)
                self.app.request("program-read", checked, hc=1)
            self.app.request("program", written, hc=1, program=p)
        self._read(p, before)

    def save(self):
        if self.busy or not self.editable() or not self.dirty():
            return
        p = self.program
        desired = list(self.work[p])
        original = list(self.original[p])
        try:
            commands = plan_changes(original, desired, p)
        except ScheduleError as exc:
            self.set_status(str(exc), RED)
            return
        if not commands:
            self.finish("Keine zu übertragenden Änderungen.")
            return
        self.begin(f"Programm {p} vor dem Speichern erneut lesen …")

        def preflight(p, response):
            try:
                fmt, active, actual = parse_program(response, p)
                self.active = active
                if fmt != 1 or actual != original:
                    self.conflicts.add(p)
                    self.finish("Programm extern geändert! Keine Schreibbefehle gesendet. Entwurf erhalten; Neu laden.", RED)
                    return
            except ScheduleError as exc:
                self.finish(f"Speichern abgebrochen: {exc}", RED)
                return

            # Confirm based on the fresh active_program from the preflight.
            if active == p and not touch_confirm(
                self, "Aktives Zeitprogramm ändern",
                f"Programm {p} ist gerade aktiv. {len(commands)} Schaltpunkte werden einzeln übertragen; der Anlagenbetrieb kann sich unmittelbar ändern.",
                "Speichern"):
                self.finish("Speichern abgebrochen. Lokale Änderungen bleiben erhalten.", YELLOW)
                return
            if active == p:
                # The touch confirmation may have been open for a long time.
                # Check the original bytes again, then begin immediately.
                def after_confirm(p, latest):
                    try:
                        fmt, new_active, data = parse_program(latest, p)
                        self.active = new_active
                        if fmt != 1 or data != original:
                            self.conflicts.add(p)
                            raise ScheduleError("Programm während der Bestätigung extern geändert")
                    except ScheduleError as exc:
                        self.finish(f"Speichern abgebrochen: {exc}", RED)
                        return
                    self._write_steps(p, desired, commands, 0)
                self.set_status("Anlagenstand nach der Bestätigung erneut prüfen …", TEXT)
                self._read(p, after_confirm)
            else:
                self._write_steps(p, desired, commands, 0)
        self._read(p, preflight)

    def _write_steps(self, p, desired, commands, index):
        if index == len(commands):
            self._recover(p, desired, None, index, len(commands))
            return
        req = dict(commands[index])
        cmd = req.pop("command")
        self.set_status(f"Schaltpunkt {index+1} von {len(commands)} wird gespeichert …", TEXT)
        self.progress.configure(maximum=len(commands), value=index)

        def done(response):
            full_request = dict(req, command=cmd)
            if not verified_step(response, full_request):
                self._recover(p, desired, self.app.describe(response)
                              if response.get("status") != "VERIFIED" else "Rücklesedaten unvollständig/abweichend",
                              index, len(commands))
                return
            self.progress.configure(value=index+1)
            # Do not tear down the busy lock between commands.
            self._write_steps(p, desired, commands, index+1)
        self.app.request(cmd, done, **req)

    def _recover(self, p, desired, failure, confirmed, total, read_attempt=1):
        self.set_status("Übertragung beendet – tatsächliches Wochenprogramm rücklesen …", TEXT)
        # Never retry writes and never attempt rollback.
        def checked(p, response):
            if response.get("status") == "BUSY" and read_attempt < 3 and self.app.connected:
                self.set_status("Anlage beschäftigt – ausschließlich Rücklesen wird erneut versucht …", YELLOW)
                self.app.root.after(1500, lambda: self._recover(p, desired, failure, confirmed, total, read_attempt+1))
                return
            try:
                fmt, active, data = parse_program(response, p)
                self._accept(p, response)
                if not failure and fmt == 1 and same_schedule(data, desired):
                    self.finish(f"Programm {p}: {total} Schaltpunkte gespeichert und vollständig rückgelesen.", GREEN)
                else:
                    reason = failure or "Endzustand weicht ab"
                    self.finish(f"{reason}. {confirmed}/{total} Befehle bestätigt. Angezeigt wird der tatsächliche Stand; keine weiteren Schreibbefehle.", RED)
            except ScheduleError as exc:
                self.uncertain.add(p)
                if not self.app.connected or response.get("status") in ("DISCONNECTED", "NOT_CONNECTED"):
                    self.pending_recovery = (p, desired, failure or "Verbindung beim Rücklesen verloren", confirmed, total)
                self.finish(f"Anlagenstand unklar ({failure or 'Rücklesen gescheitert'}; {confirmed}/{total} bestätigt). Neu laden vor weiterer Bearbeitung. {exc}", RED)
        self._read(p, checked)

    def recover_after_reconnect(self):
        if self.pending_recovery and not self.busy and self.app.active_tx is None:
            args = self.pending_recovery
            self.pending_recovery = None
            self.program = args[0]
            self.begin("Verbindung wiederhergestellt – Anlagenstand rücklesen …")
            self._recover(*args)
