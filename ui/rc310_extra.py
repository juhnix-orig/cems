"""Warmwasser page, using the existing schedule engine; simple radiator curve."""
import tkinter as tk
from schedule_editor import (ScheduleEditor, button, label, touch_confirm,
                            BG, PANEL, TEXT, MUTED, BLUE, ORANGE, YELLOW, GREEN, RED)
from schedule_model import (ScheduleError, byte_array, validate, pair, EMPTY,
                            offset, same_schedule)

def response_data(result, typ, size, offset_=0):
    data = result.get("data")
    if (result.get("status") != "READ" or result.get("ack") is not False
            or result.get("target") != "0x10" or result.get("type") != typ
            or result.get("offset") != offset_ or not byte_array(data, size)):
        raise ScheduleError("Rücklesefehler: " + str(result.get("status", "ungültig")))
    return data

def normalize_dhw(result):
    raw = response_data(result, "0x02FF", 84)
    if result.get("complete") is not True:
        raise ScheduleError("Warmwasserprogramm unvollständig")
    # Explicit, isolated adapter: the heating editor uses 1/3 internally,
    # this RC310's water program uses 1/2. Reject unknown occupied levels.
    cooked = []
    for mode, tick in zip(raw[::2], raw[1::2]):
        if tick == EMPTY:
            cooked.extend((3, EMPTY))
        elif mode in (1, 2):
            cooked.extend((1 if mode == 1 else 3, tick))
        else:
            raise ScheduleError(f"Unbekannte Warmwasserstufe {mode}; keine Bearbeitung")
    validate(cooked)
    return dict(result, program=1, active_program=1, format=1, hc=1, data=cooked)

def dhw_wire_request(req, original):
    d, s = req["day"], req["slot"]
    mode, tick = pair(original, d, s)
    wire = dict(day=d, slot=s, old_level=1 if mode==1 else 2, old_tick=tick)
    if req["command"]=="schedule-clear":
        return "dhw-schedule-clear", wire
    wire.update(value=1 if req["value"]==1 else 2, minutes=req["minutes"])
    return "dhw-schedule-write", wire

def verified_dhw(r, cmd, wire):
    data=r.get("data")
    return (r.get("status")=="VERIFIED" and r.get("ack") is True
            and r.get("target")=="0x10" and r.get("type")=="0x02FF"
            and r.get("offset")==offset(wire["day"],wire["slot"])
            and byte_array(data,2)
            and (data[1]==255 if cmd=="dhw-schedule-clear" else
                 data==[wire["value"],wire["minutes"]//15]))

class DhwScheduleEditor(ScheduleEditor):
    def _build(self):
        super()._build()
        self.heading.configure(text="Warmwasser-Zeitprogramm")
        for btn in self.program_buttons.values():
            btn.pack_forget()
        self.activate_btn.pack_forget()
        self.copy_week_btn.pack_forget()

    def refresh(self):
        super().refresh()
        self.active_label.configure(text="Eigenes Programm" if self.active==1 else "—")
        self.comfort_label.configure(text="■ Normal (Stufe 2)")
        self.eco_label.configure(text="■ Reduziert (Stufe 1)")
        data=self.work.get(1)
        if data:
            for s, ws in enumerate(self.slot_widgets):
                level,tick=pair(data,self.day,s)
                ws[3].configure(text=({1:"Reduziert",3:"Normal"}.get(level,"?") if tick!=EMPTY else "—"))

    def shown(self):
        if self.dirty():
            self.finish("Lokale Änderungen bleiben erhalten.",YELLOW)
            return
        self.begin("Warmwasser-Zeitprogramm lesen …")
        self._read(1,self._loaded)

    def _read(self,p,callback):
        def mode_checked(r):
            try:
                raw=response_data(r,"0x02F5",12)
                if raw[0]!=1 or raw[2]!=4:
                    raise ScheduleError("RC310: Warmwasser nicht im eigenen Zeitprogramm")
            except ScheduleError as exc:
                callback(1,dict(status=str(exc)))
                return
            def got(result):
                try:
                    result=normalize_dhw(result)
                except ScheduleError as exc:
                    result=dict(status=str(exc))
                callback(1,result)
            self.app.request("dhw-schedule-read",got,timeout=self.app.schedule_timeout)
        self.app.request("dhw-settings-read",mode_checked,timeout=35)

    def _write_steps(self,p,desired,commands,index):
        if index==len(commands):
            self._recover(p,desired,None,index,len(commands))
            return
        cmd,wire=dhw_wire_request(commands[index],self.original[p])
        self.set_status(f"Warmwasser-Schaltpunkt {index+1} von {len(commands)} speichern …",TEXT)
        self.progress.configure(maximum=len(commands),value=index)
        def done(response):
            if not verified_dhw(response,cmd,wire):
                self._recover(p,desired,self.app.describe(response),index,len(commands))
                return
            self.progress.configure(value=index+1)
            self._write_steps(p,desired,commands,index+1)
        self.app.request(cmd,done,timeout=90,**wire)

def curve_snapshot(curve, settings, outside):
    c=response_data(curve,"0x029B",9)
    s=response_data(settings,"0x02AF",11)
    o=response_data(outside,"0x0240",11)
    if c[:2]!=[2,1]:
        raise ScheduleError("Nur einfache Heizkurve mit Heizkörpern unterstützt")
    base,end,limit=s[8],s[4],c[8]
    low=o[10]-(256 if o[10]>=128 else 0)
    if not (20<=base<=end<=limit<=90 and end>=30 and -40<=low<20):
        raise ScheduleError("Unplausible Heizkurvendaten")
    return (base,end,limit,low,list(c),list(s),list(o))

def curve_plan(old, new):
    base,end=new
    if not (20<=base<=end<=old[2] and 30<=end):
        raise ScheduleError("Fußpunkt/Endpunkt oder Vorlauflimit ungültig")
    steps=[]
    if base!=old[0]: steps.append(("curve-base",base,old[0]))
    if end!=old[1]: steps.append(("curve-end",end,old[1]))
    # Raising the base above the old end requires changing the end first.
    if base>old[1]: steps.reverse()
    return steps

class CurveEditor(tk.Frame):
    def __init__(self,app):
        super().__init__(app.root,bg=BG)
        self.app=app;self.busy=False;self.original=None;self.work=None
        top=tk.Frame(self,bg=BG);top.pack(fill="x",padx=14,pady=10)
        label(top,"Heizkurve · HK 1",22,bg=BG).pack(side="left")
        self.summary=label(top,"",13,bg=BG,fg=MUTED);self.summary.pack(side="right")
        main=tk.Frame(self,bg=BG);main.pack(fill="both",expand=True,padx=12)
        self.graph=tk.Canvas(main,bg=PANEL,highlightthickness=0,width=600,height=320)
        self.graph.pack(side="left",fill="both",expand=True,padx=(0,8))
        self.graph.bind("<Configure>",lambda _:self.draw())
        right=tk.Frame(main,bg=PANEL,width=320);right.pack(side="right",fill="y")
        right.pack_propagate(False)
        self.points=[];self.adjusters=[]
        for i,name in enumerate(("Fußpunkt","Endpunkt")):
            item=tk.Frame(right,bg=PANEL);item.pack(fill="x",padx=10,pady=22)
            label(item,name,18).pack()
            row=tk.Frame(item,bg=PANEL);row.pack(fill="x",pady=8)
            minus=button(row,"−",lambda j=i:self.adjust(j,-1),size=22,width=3)
            minus.pack(side="left",ipady=8)
            v=label(row,"— °C",26);v.pack(side="left",fill="x",expand=True)
            plus=button(row,"+",lambda j=i:self.adjust(j,1),size=22,width=3)
            plus.pack(side="right",ipady=8)
            self.points.append(v);self.adjusters.append((minus,plus))
        self.info=label(right,"",12,fg=MUTED,wraplength=285,justify="left")
        self.info.pack(fill="x",padx=12)
        self.status=label(self,"Noch keine Heizkurve geladen",13,bg=BG,anchor="w")
        self.status.pack(fill="x",padx=15,pady=5)
        bar=tk.Frame(self,bg=BG);bar.pack(fill="x",padx=10,pady=(4,9))
        self.save_btn=button(bar,"Speichern",self.save,bg="#226640",size=15)
        self.reload_btn=button(bar,"Neu laden",self.reload,size=15)
        self.discard_btn=button(bar,"Verwerfen",self.discard,size=15)
        self.back_btn=button(bar,"Zurück",self.back,size=15)
        for widget in (self.save_btn,self.reload_btn,self.discard_btn,self.back_btn):
            widget.pack(side="left",fill="x",expand=True,padx=3,ipady=7)
        self.refresh()

    def dirty(self):
        return self.original is not None and self.work is not None and tuple(self.work)!=self.original[:2]

    def set_status(self,message,color=MUTED):
        self.status.configure(text=message,fg=color)

    def refresh(self):
        free=not self.busy and self.app.active_tx is None
        for widget,enabled in ((self.reload_btn,free and self.app.connected),(self.back_btn,free),
                               (self.discard_btn,free and self.dirty()),(self.save_btn,free and self.dirty() and self.app.connected)):
            widget.configure(state="normal" if enabled else "disabled")
        for i,p in enumerate(self.points):
            p.configure(text="— °C" if self.work is None else f"{self.work[i]} °C")
            for widget,delta in zip(self.adjusters[i],(-1,1)):
                candidate=list(self.work or (0,0));candidate[i]+=delta
                ok=free and self.original is not None
                if ok:
                    try: curve_plan(self.original,candidate)
                    except ScheduleError: ok=False
                widget.configure(state="normal" if ok else "disabled")
        if self.original:
            b,e,lim,low,*_=self.original
            self.summary.configure(text="Heizkörper · Außentemperatur mit Fußpunkt")
            self.info.configure(text=f"Max. Vorlauf: {lim} °C\nMin. Außentemperatur: {low} °C\nGrafik: vereinfachte Grundkurve")
        else:
            self.summary.configure(text="");self.info.configure(text="")
        self.draw()

    def draw(self):
        g=self.graph;g.delete("all")
        if not self.original or self.work is None: return
        w,h=max(300,g.winfo_width()),max(200,g.winfo_height())
        x0,x1,y0,y1=52,w-16,25,h-42
        low=self.original[3];limit=self.original[2]
        def x(t): return x0+(t-low)*(x1-x0)/(20-low)
        def y(t): return y1-(t-10)*(y1-y0)/80
        for t in range(10,91,10):
            g.create_line(x0,y(t),x1,y(t),fill="#3e464b")
            g.create_text(x0-8,y(t),text=str(t),anchor="e",fill=MUTED,font=("Arial",11))
        for t in sorted(set([low,20]+[t for t in range(-40,21,5) if low<t<20])):
            g.create_line(x(t),y0,x(t),y1,fill="#3e464b")
            g.create_text(x(t),y1+12,text=str(t),fill=MUTED,font=("Arial",10))
        g.create_text(x0,12,text="Vorlauf °C",anchor="w",fill=TEXT)
        g.create_text(x1,h-8,text="Außen °C",anchor="e",fill=TEXT)
        b,e=self.work
        ob,oe=self.original[:2]
        if self.dirty(): g.create_line(x(low),y(oe),x(20),y(ob),fill=MUTED,width=2,dash=(5,4))
        g.create_line(x0,y(limit),x1,y(limit),fill=RED,dash=(3,4))
        g.create_line(x(low),y(e),x(20),y(b),fill=ORANGE,width=4)
        for xx,yy in ((x(low),y(e)),(x(20),y(b))):
            g.create_oval(xx-5,yy-5,xx+5,yy+5,fill=ORANGE,outline=TEXT)

    def adjust(self,i,delta):
        if self.busy or self.work is None:return
        candidate=list(self.work);candidate[i]+=delta
        try:curve_plan(self.original,candidate)
        except ScheduleError:return
        self.work=candidate;self.set_status("Lokal geändert — noch nicht gespeichert",YELLOW);self.refresh()

    def _read(self,callback):
        replies=[]
        def rec(result):
            replies.append(result)
            if result.get("status")!="READ":callback(None,self.app.describe(result));return
            if len(replies)==3:
                try:value=curve_snapshot(*replies)
                except ScheduleError as exc:callback(None,str(exc))
                else:callback(value,None)
                return
            cmd=("curve-read","curve-settings-read","outdoor-settings-read")[len(replies)]
            self.app.request(cmd,rec,timeout=35,**({"hc":1} if cmd!="outdoor-settings-read" else {}))
        self.app.request("curve-read",rec,timeout=35,hc=1)

    def shown(self):
        if self.dirty():self.set_status("Lokale Änderungen bleiben erhalten.",YELLOW);self.refresh()
        else:self.reload()

    def reload(self):
        if self.busy:return
        if self.dirty() and not touch_confirm(self,"Neu laden","Lokale Änderungen verwerfen?","Neu laden"):return
        self.busy=True;self.set_status("Heizkurve am RC310 lesen …");self.refresh()
        def received(value,error):
            self.original=value;self.work=list(value[:2]) if value else None;self.busy=False
            self.set_status(error or "Heizkurve vollständig gelesen.",RED if error else GREEN);self.refresh()
        self._read(received)

    def discard(self):
        if self.original and not self.busy:
            self.work=list(self.original[:2]);self.set_status("Lokale Änderungen verworfen.");self.refresh()

    def back(self):
        if self.busy:return
        if self.dirty() and not touch_confirm(self,"Zurück","Lokale Änderungen bleiben erhalten.","Zurück"):return
        self.app.show_dashboard()

    def save(self):
        if self.busy or not self.dirty():return
        original=self.original;desired=list(self.work)
        try:steps=curve_plan(original,desired)
        except ScheduleError as exc:self.set_status(str(exc),RED);return
        if not touch_confirm(self,"Heizkurve ändern",f"Fußpunkt {original[0]} → {desired[0]} °C; Endpunkt {original[1]} → {desired[1]} °C. Änderungen am aktiven Heizkreis übertragen?","Speichern"):return
        self.busy=True;self.set_status("Aktuellen Reglerstand vor dem Schreiben prüfen …");self.refresh()
        def before(value,error):
            if error or value!=original:
                self.busy=False;self.original=None;self.work=None
                self.set_status(error or "Reglerdaten extern geändert — neu laden.",RED);self.refresh();return
            self._write(steps,0,desired)
        self._read(before)

    def _write(self,steps,i,desired):
        if i==len(steps):self._finish_write(desired,None);return
        cmd,value,old=steps[i]
        self.set_status(f"Heizkurvenparameter {i+1}/{len(steps)} speichern …")
        def done(r):
            if (r.get("status")!="VERIFIED" or r.get("ack") is not True or r.get("type")!="0x02AF"
                    or r.get("target")!="0x10" or r.get("offset")!=(8 if cmd=="curve-base" else 4) or r.get("data")!=[value]):
                self._finish_write(desired,self.app.describe(r));return
            self._write(steps,i+1,desired)
        self.app.request(cmd,done,timeout=90,hc=1,value=value,old_value=old)

    def _finish_write(self,desired,failure):
        self.set_status("Tatsächlichen Reglerstand erneut lesen …")
        def received(value,error):
            self.original=value;self.work=list(value[:2]) if value else None;self.busy=False
            ok=not failure and not error and self.work==desired
            self.set_status("Heizkurve gespeichert und rückgelesen." if ok else
                            f"Nicht vollständig bestätigt: {failure or error or 'Abweichung'}. Keine weiteren Schreibbefehle.",GREEN if ok else RED)
            self.refresh()
        self._read(received)
