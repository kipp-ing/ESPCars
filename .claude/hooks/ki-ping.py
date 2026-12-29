#!/usr/bin/env python3
"""Hooks der KI-Ping-Methode (Spec 006 §2).

SessionStart (startup, clear, compact): gibt der Sitzung Phase aus ki-ping.md und docs/handover.md.
SubagentStart: gibt jedem Subagenten den Aufwand mit (§2.8).
UserPromptSubmit: voll nur, wenn sich Phase, nächster Schritt oder Aufwand geändert haben, sonst eine Zeile.
  Der Aufwand (Spec 006 §2.8) und die Erfahrung (§2.11) kommen jedes Mal mit.
  Offenes Repository, offenes Spezifikationsverfahren und fälliges Review werden jedes Mal genannt.
PreToolUse (Write, Edit, MultiEdit): der Mensch entscheidet bei
  - Phasenwechsel ohne Repository auf einem Server (auch struktur → konzept),
  - AGENTS.md (AGENTS.md Zeile 5),
  - Phasenwechsel in ki-ping.md (außer struktur → konzept, spezifikation ⇄ umsetzung),
    neues spec-verfahren, neu gesetztes „freigegeben“/„approved“,
  - Code in work/ vor der Phase spezifikation, in proto/ vor erkundung (Nachfrage, M2, M5).
  Idee oder Konzept nach dem Konzept geändert: einmal je Sitzung Hinweis auf Rücksprung (§2.10).
  Neue Testdatei: nur ein Hinweis mit dem Aufwand, in proto/: Prototyp ohne Tests. Keine Nachfrage.
"""
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(os.environ.get("CLAUDE_PROJECT_DIR", ".")).resolve()
STAND = ROOT / "ki-ping.md"
VOR_SPEC = {"setup", "struktur", "konzept", "erkundung"}
VOR_PROTO = {"setup", "struktur", "konzept"}
KONZEPT = {"docs/idee.md", "docs/konzept.md"}
NACH_KONZEPT = {"spezifikation", "umsetzung", "abnahme"}
# Übergänge ohne Ja des Menschen (Jan, 2026-12-22; spezifikation ⇄ umsetzung frei, Spec 006 §6.12).
AUTOMATISCH = {("struktur", "konzept"), ("spezifikation", "umsetzung"), ("umsetzung", "spezifikation")}


def lesen():
    try:
        return STAND.read_text(encoding="utf-8")
    except OSError:
        return ""


def stand():
    text = lesen()
    phase = re.search(r"^phase:\s*(\S+)", text, re.M)
    nxt = re.search(r"^next:\s*(.+)$", text, re.M)
    return (phase.group(1) if phase else None), (nxt.group(1).strip() if nxt else None)


def aufwand():
    m = re.search(r"^aufwand:\s*(.*)$", lesen(), re.M)
    return m.group(1).strip() if m and m.group(1).strip() else "offen"


def erklaeren():
    """Spec 006 §2.11: wie viel Warum der Mensch braucht."""
    m = re.search(r"^erfahrung:\s*(\S*)", lesen(), re.M)
    stufe = m.group(1) if m and m.group(1) and m.group(1) != "offen" else None
    if not stufe:
        return " Erfahrung offen: fragen, experte, erfahren oder unerfahren (Skill, Erklären)."
    return f" Erfahrung {stufe}: methodische Schritte mit Warum erklären (Skill, Erklären)."


# Abschluss nach jedem Schritt (Spec 006 §2.9): geänderte Zeilen in work/ seit dem letzten Review.
REVIEW_ANBIETEN, REVIEW_JETZT = 1000, 2000
LEERER_BAUM = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"


def review_hinweis(phase):
    if phase not in {"spezifikation", "umsetzung"} or not (ROOT / "work").is_dir():
        return ""
    m = re.search(r"^review:\s*(\S*)", lesen(), re.M)
    basis = m.group(1) if m and m.group(1) and m.group(1) != "offen" else LEERER_BAUM
    try:
        r = subprocess.run(["git", "-C", str(ROOT), "diff", "--numstat", basis, "--", "work"],
                           capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return ""
    if r.returncode != 0:
        return f" review: {basis} ist kein Commit, berichtigen."
    zeilen = sum(int(a) + int(d) for a, d, _ in (l.split("\t", 2) for l in r.stdout.splitlines())
                 if a.isdigit() and d.isdigit())
    if zeilen >= REVIEW_JETZT:
        return (f" Seit dem letzten Review {zeilen} Zeilen in work/ geändert. Die Methode sagt: Jetzt "
                "Review und Doku, bevor weitergebaut wird (Skill, Abschluss).")
    if zeilen >= REVIEW_ANBIETEN:
        return f" Seit dem letzten Review {zeilen} Zeilen in work/ geändert: Review und Doku anbieten (Skill, Abschluss)."
    return ""


def ohne_remote():
    try:
        r = subprocess.run(["git", "-C", str(ROOT), "remote"], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return " Kein Git gefunden."
    if r.returncode != 0:
        return " Noch kein Git-Repository: anlegen."
    if not r.stdout.strip():
        return " Kein Repository auf einem Server: Pflicht, ansprechen (Skill, Repository)."
    return ""


def verfahren_offen(phase):
    if phase not in {"spezifikation", "umsetzung"}:
        return ""
    m = re.search(r"^spec-verfahren:\s*(.*)$", lesen(), re.M)
    if m and m.group(1).strip() and not m.group(1).strip().startswith("offen"):
        return ""
    return " Spezifikationsverfahren offen: vorschlagen, mit Folgen, der Mensch legt fest."


def mass(auf):
    """Spec 006 §2.8: Verbot mit Namen wirkt, ein Motto nicht (arXiv 2612.04613)."""
    return (f"Aufwand {auf}: Nur was Spec oder Mensch verlangen. Keine zusätzlichen Tests, Prüfungen, "
            "Fehlerbehandlung, Doku oder Umbauten, Ideen dafür höchstens als eine Zeile am Ende. "
            "Getestet wird, was Testkonzept und Spec nennen.")


def out(event, **fields):
    print(json.dumps({"hookSpecificOutput": {"hookEventName": event, **fields}}, ensure_ascii=False))


def neuer_text(tool, inp):
    if tool == "Write":
        return inp.get("content", "")
    if tool == "Edit":
        return inp.get("new_string", "")
    if tool == "MultiEdit":
        return "\n".join(e.get("new_string", "") for e in inp.get("edits", []))
    return ""


TESTDATEI = re.compile(r"(^|/)(tests?/|test_[^/]*$|[^/]*_test\.[^/]*$|[^/]*\.(test|spec)\.[^/]*$)")
FREIGABE = re.compile(r"(?<!nicht )(?<!not )\b(freigegeben|approved)\b", re.I)


def freigaben(text):
    return len(FREIGABE.findall(text))


def vorher(tool, inp, p):
    """Text, den das Werkzeug ersetzt: bei Edit old_string, bei Write die bisherige Datei."""
    if tool == "Edit":
        return inp.get("old_string", "")
    if tool == "MultiEdit":
        return "\n".join(e.get("old_string", "") for e in inp.get("edits", []))
    try:
        return p.read_text(encoding="utf-8")
    except OSError:
        return ""


def frage(grund):
    out("PreToolUse", permissionDecision="ask", permissionDecisionReason=f"KI Ping: {grund}")


def main():
    data = json.load(sys.stdin)
    event = data.get("hook_event_name")
    phase, nxt = stand()

    if event == "SubagentStart":
        auf = aufwand()
        if phase and not auf.startswith("offen"):
            out(event, additionalContext=f"KI Ping, Phase {phase}. " + mass(auf))
        return

    if event in ("SessionStart", "UserPromptSubmit"):
        if not phase:
            return
        auf = aufwand()
        offen = erklaeren() + verfahren_offen(phase) + review_hinweis(phase) + ohne_remote()
        if auf.startswith("offen") and phase not in VOR_PROTO:
            offen += " Aufwand offen: einschätzen (Skill, Aufwand)."
        stufe = "" if auf.startswith("offen") else " " + mass(auf)
        datei = f".claude/skills/ki-ping/phasen/{phase}.md"
        datei = datei if (ROOT / datei).exists() else "keine Phasendatei"
        merk = Path(tempfile.gettempdir()) / f"ki-ping-{data.get('session_id', 'x')}"
        stand_jetzt = f"{phase}|{nxt}|{auf}"
        if event == "SessionStart":
            try:
                ueb = (ROOT / "docs" / "handover.md").read_text(encoding="utf-8").strip() or "keine"
            except OSError:
                ueb = "keine"
            text = (f"KI-Ping-Methode, Phase: {phase}. Nächster Schritt: {nxt or 'offen'}.\n"
                    f"Übergabe (docs/handover.md):\n{ueb}\n"
                    f"Skill ki-ping, dazu {datei}. Beginne mit einem Satz: wo wir stehen, was wir machen.")
        else:
            try:
                alt = merk.read_text(encoding="utf-8")
            except OSError:
                alt = ""
            if alt == stand_jetzt:
                text = f"KI Ping: {phase}."
            else:
                text = f"KI Ping: Phase {phase}, nächster Schritt: {nxt or 'offen'}. Dazu {datei}."
        try:
            merk.write_text(stand_jetzt, encoding="utf-8")
        except OSError:
            pass
        out(event, additionalContext=text + stufe + offen)
        return

    if event != "PreToolUse":
        return
    tool = data.get("tool_name", "")
    inp = data.get("tool_input", {})
    pfad = inp.get("file_path")
    if not pfad:
        return
    p = Path(pfad)
    p = (ROOT / p if not p.is_absolute() else p).resolve()
    try:
        rel = p.relative_to(ROOT)
    except ValueError:
        return
    text = neuer_text(tool, inp)

    if rel.as_posix() == "AGENTS.md":
        return frage("AGENTS.md ändert nur der Mensch. Ja?")
    if rel.as_posix() == "ki-ping.md":
        neu = re.search(r"^phase:\s*(\S+)", text, re.M)
        wechsel = phase is not None and neu and neu.group(1) != phase
        if wechsel and ohne_remote():
            return frage(f"Phasenwechsel {phase} → {neu.group(1)} ohne Repository auf einem Server. "
                         "Die Methode sagt: erst das Repository. Trotzdem?")
        if wechsel and (phase, neu.group(1)) not in AUTOMATISCH:
            return frage(f"Phasenwechsel {phase} → {neu.group(1)} macht der Mensch. Ja? "
                         "Danach mit /clear frisch weiter, die Übergabe steht in docs/handover.md.")
        sv = re.search(r"^spec-verfahren:\s*(.*)$", text, re.M)
        alt = re.search(r"^spec-verfahren:\s*(.*)$", lesen(), re.M)
        if (sv and not sv.group(1).strip().startswith("offen")
                and sv.group(1).strip() != (alt.group(1).strip() if alt else "")):
            return frage("Das Spezifikationsverfahren legt der Mensch fest. Sind die Folgen klar? Ja?")
    if freigaben(text) > freigaben(vorher(tool, inp, p)):
        return frage(f"Freigabe in {rel} setzt nur der Mensch. Ja?")
    if rel.as_posix() in KONZEPT and phase in NACH_KONZEPT:
        merk = Path(tempfile.gettempdir()) / f"ki-ping-konzept-{data.get('session_id', 'x')}"
        if not merk.exists():
            try:
                merk.write_text("1", encoding="utf-8")
            except OSError:
                pass
            return out("PreToolUse", additionalContext=f"KI Ping: Änderung an {rel} in Phase {phase}. Nur "
                       "nachziehen, oder eine Grundsatzfrage? Dann Rücksprung vorschlagen: Übergabe, "
                       "phase: konzept, /clear (Skill, Weich lenken).")
    top = rel.parts[0] if rel.parts else ""
    if (top == "work" and phase in VOR_SPEC) or (top == "proto" and phase in VOR_PROTO):
        return frage(f"Phase {phase}: Die Methode sieht noch keinen Code vor ({rel}). Trotzdem?")
    auf = aufwand()
    if tool == "Write" and not p.exists() and TESTDATEI.search(rel.as_posix()) and top == "proto":
        return out("PreToolUse", additionalContext=f"KI Ping: neue Testdatei {rel} im Prototyp. Ein Prototyp ist "
                   "ein Prinzipnachweis: keine Tests, Versuch und Irrtum, bis es läuft.")
    if tool == "Write" and not p.exists() and TESTDATEI.search(rel.as_posix()) and not auf.startswith("offen"):
        out("PreToolUse", additionalContext=f"KI Ping: neue Testdatei {rel}. Steht sie in Testkonzept oder Spec? " + mass(auf))


if __name__ == "__main__":
    try:
        main()
    except Exception as e:  # ein Hook-Fehler darf die Arbeit nicht blockieren
        print(f"ki-ping hook: {e}", file=sys.stderr)
