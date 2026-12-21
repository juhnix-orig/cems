"""Pure data/validation helpers for RC310 format-1 schedules (no GUI or MQTT)."""
from itertools import combinations

DAYS = ("Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag", "Sonntag")
LEVELS = {1: "Eco", 3: "Komfort"}
SLOTS = 6
DATA_SIZE = 84
EMPTY = 255
MAX_TICK = 95


class ScheduleError(ValueError):
    pass


def byte_array(value, length=None):
    return (isinstance(value, list)
            and (length is None or len(value) == length)
            and all(type(x) is int and 0 <= x <= 255 for x in value))


def parse_program(response, program):
    """Reject incomplete, unrelated, malformed or wrong-format metadata."""
    if response.get("status") != "READ":
        raise ScheduleError("Lesefehler: " + str(response.get("status", "unbekannt")))
    if (type(response.get("program")) is not int or response["program"] != program
            or type(response.get("active_program")) is not int
            or response["active_program"] not in (1, 2)
            or type(response.get("format")) is not int
            or response.get("hc", 1) != 1
            or response.get("complete") is not True
            or not byte_array(response.get("data"), DATA_SIZE)):
        raise ScheduleError("Unvollständige oder ungültige Wochenprogrammantwort")
    return response["format"], response["active_program"], list(response["data"])


def offset(day, slot):
    return day * 12 + slot * 2


def pair(data, day, slot):
    i = offset(day, slot)
    return tuple(data[i:i+2])


def put(data, day, slot, level, tick):
    i = offset(day, slot)
    data[i:i+2] = [level, tick]


def day_points(data, day):
    return [(slot, *pair(data, day, slot)) for slot in range(SLOTS)
            if pair(data, day, slot)[1] != EMPTY]


def valid_day(data, day):
    ticks = [tick for _, _, tick in day_points(data, day)]
    return all(0 <= tick <= MAX_TICK for tick in ticks) and ticks == sorted(set(ticks))


def validate(data):
    if not byte_array(data, DATA_SIZE):
        raise ScheduleError("84 Datenbytes erforderlich")
    for day in range(7):
        if not valid_day(data, day):
            raise ScheduleError(f"{DAYS[day]}: Zeiten ungültig, doppelt oder nicht aufsteigend")


def semantic_pair(p):
    return (None, EMPTY) if p[1] == EMPTY else p


def same_schedule(a, b):
    return all(semantic_pair(pair(a, d, s)) == semantic_pair(pair(b, d, s))
               for d in range(7) for s in range(SLOTS))


def change_tick(data, day, slot, delta):
    level, tick = pair(data, day, slot)
    if tick == EMPTY or level not in LEVELS or not valid_day(data, day):
        raise ScheduleError("Dieser Schaltpunkt ist nicht bearbeitbar")
    result = list(data)
    if not 0 <= tick + delta <= MAX_TICK:
        raise ScheduleError("Erlaubt: 00:00 bis 23:45")
    put(result, day, slot, level, tick + delta)
    if not valid_day(result, day):
        raise ScheduleError("Schaltzeiten dürfen einander nicht erreichen oder überholen")
    return result


def toggle_level(data, day, slot):
    level, tick = pair(data, day, slot)
    if tick == EMPTY or level not in LEVELS:
        raise ScheduleError("Unbekanntes Niveau: unverändert belassen")
    result = list(data)
    put(result, day, slot, 1 if level == 3 else 3, tick)
    return result


def clear_slot(data, day, slot):
    level, tick = pair(data, day, slot)
    if tick != EMPTY and level not in LEVELS:
        raise ScheduleError("Unbekanntes Niveau: unverändert belassen")
    result = list(data)
    put(result, day, slot, level, EMPTY)
    return result


def add_point(data, day, tick=None):
    """Insert a point, choosing original slots wherever possible.
    Do not relocate unknown levels. Old unused bytes remain untouched.
    """
    if not valid_day(data, day):
        raise ScheduleError("Tagesprogramm enthält ungültige Zeiten")
    old = day_points(data, day)
    if len(old) == SLOTS:
        raise ScheduleError("Alle sechs Schaltpunkte sind belegt")
    used = {t for _, _, t in old}
    if tick is None:
        ideal = old[-1][2] + 4 if old else 24
        # Prefer adding after the last point, but support a full late evening.
        candidates = sorted((t for t in range(96) if t not in used),
                            key=lambda t: (abs(t - ideal), t))
    else:
        if not 0 <= tick <= MAX_TICK or tick in used:
            raise ScheduleError("Zeit ungültig oder schon belegt")
        candidates = [tick]
    for new_tick in candidates:
        previous = [l for _, l, t in old if t < new_tick]
        level = 1 if previous and previous[-1] == 3 else 3
        ordered = sorted(old + [(None, level, new_tick)], key=lambda p: p[2])
        best = None
        for slots in combinations(range(SLOTS), len(ordered)):
            if any(l not in LEVELS and s != target
                   for (s, l, _), target in zip(ordered, slots)):
                continue
            trial = list(data)
            for s in range(SLOTS):
                l, t = pair(trial, day, s)
                if t != EMPTY:
                    put(trial, day, s, l, EMPTY)
            for (_, l, t), target in zip(ordered, slots):
                put(trial, day, target, l, t)
            if any(pair(data, day, s)[1] != EMPTY and pair(data, day, s)[0] not in LEVELS
                   and pair(trial, day, s) != pair(data, day, s) for s in range(SLOTS)):
                continue
            cost = (sum(s is not None and s != target for (s, _, _), target in zip(ordered, slots)),
                    sum(semantic_pair(pair(data, day, s)) != semantic_pair(pair(trial, day, s))
                        for s in range(SLOTS)))
            if best is None or cost < best[0]:
                best = (cost, trial)
        if best:
            return best[1]
    raise ScheduleError("Kein freier Slot ohne Änderung eines unbekannten Niveaus")


def copy_day(source, source_day, dest, dest_day):
    """Copy occupied slots, preserve destination bytes of empty slots."""
    if not valid_day(source, source_day):
        raise ScheduleError("Quelltag enthält ungültige Zeiten")
    result = list(dest)
    for slot in range(SLOTS):
        new = pair(source, source_day, slot)
        old = pair(dest, dest_day, slot)
        if semantic_pair(old) == semantic_pair(new):
            continue
        if ((old[1] != EMPTY and old[0] not in LEVELS)
                or (new[1] != EMPTY and new[0] not in LEVELS)):
            raise ScheduleError("Kopieren würde ein unbekanntes Niveau ändern/übertragen")
        put(result, dest_day, slot, old[0] if new[1] == EMPTY else new[0], new[1])
    return result


def copy_week(source, dest):
    result = list(dest)
    for day in range(7):
        result = copy_day(source, day, result, day)
    return result


def intervals(data, day):
    """Return (start tick, end tick, level) with cyclic carry across midnight.
    None = no known previous point in the entire week, unknown codes kept.
    Invalid raw ticks are never given a fabricated time.
    """
    if not valid_day(data, day):
        return [(0, 96, None)]
    start_level = None
    for backwards in range(1, 8):
        prior = (day - backwards) % 7
        pts = day_points(data, prior)
        if not valid_day(data, prior):
            break
        if pts:
            start_level = pts[-1][1]
            break
    result = []
    pos = 0
    for _, level, tick in day_points(data, day):
        if tick > pos:
            result.append((pos, tick, start_level))
        start_level = level
        pos = tick
    if pos < 96:
        result.append((pos, 96, start_level))
    return result


def plan_changes(original, desired, program):
    """Minimal per-slot writes, clear first, then choose writes that maintain
    chronology in each intermediate day. Never silently change unknown levels.
    """
    validate(original)
    validate(desired)
    pending = []
    current = list(original)
    for d in range(7):
        for s in range(SLOTS):
            old, new = pair(original, d, s), pair(desired, d, s)
            if semantic_pair(old) == semantic_pair(new):
                continue
            if ((old[1] != EMPTY and old[0] not in LEVELS)
                    or (new[1] != EMPTY and new[0] not in LEVELS)):
                raise ScheduleError("Unbekanntes Temperaturniveau darf nicht geändert werden")
            req = dict(hc=1, program=program, format=1, day=d, slot=s)
            if new[1] == EMPTY:
                req["command"] = "schedule-clear"
            else:
                req.update(command="schedule-write", minutes=new[1] * 15, value=new[0])
            pending.append((d, s, new, req))
    out = []
    # Write order considers possible transient collisions and preserves slot IDs.
    while pending:
        choice = None
        for item in sorted(pending, key=lambda x: x[2][1] != EMPTY):
            d, s, new, req = item
            trial = list(current)
            put(trial, d, s, *new)
            if valid_day(trial, d):
                choice = item
                current = trial
                out.append(req)
                break
        if choice is None:
            raise ScheduleError("Kein sicherer Schreibablauf ohne zusätzliche Zwischenänderungen")
        pending.remove(choice)
    return out


def verified_step(response, req):
    if response.get("status") != "VERIFIED":
        return False
    if response.get("program", req["program"]) != req["program"]:
        return False
    if response.get("format", 1) != 1 or response.get("hc", 1) != 1:
        return False
    if response.get("offset") != offset(req["day"], req["slot"]):
        return False
    data = response.get("data")
    if not byte_array(data, 2) or response.get("ack") is not True:
        return False
    if req["command"] == "schedule-clear":
        return data[1] == EMPTY
    return data == [req["value"], req["minutes"] // 15]


def format_tick(tick):
    if tick == EMPTY:
        return "—"
    if not 0 <= tick <= MAX_TICK:
        return f"Byte {tick}"
    return f"{tick // 4:02d}:{(tick % 4) * 15:02d}"


def demo_programs():
    """Only for explicit offline mode; not used in live mode."""
    a, b = [1, EMPTY] * 42, [1, EMPTY] * 42
    for d in range(7):
        for s, (level, tick) in enumerate([(1, 2), (3, 34)] if d < 5 else [(1, 6), (3, 36)]):
            put(a, d, s, level, tick)
        for s, (level, tick) in enumerate([(3, 24), (1, 32), (3, 64), (1, 92)] if d < 5 else [(3, 32), (1, 92)]):
            put(b, d, s, level, tick)
    return {1: a, 2: b}
