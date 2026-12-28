---
name: ki-ping
description: Die KI-Ping-Methode dieses Projekts, Phasen, Ordner, was als Nächstes dran ist. Bei jeder Arbeit in diesem Repository verwenden, auch bei „wo stehen wir?“ und vor jedem Phasenwechsel.
---

# KI-Ping-Methode

Fassung 14, aus ki-ping-schulung `specs/006-methode-als-skills.md`, nachgeschärft im Pilot.

## Weich lenken

Nichts hart, aber vieles weich mit wenig Worten lenken.

- **Je Phase eine Datei:** Zu Beginn einer Phase oder Sitzung `phasen/<phase>.md` neben diesem
  Skill lesen, nur die der aktuellen Phase.
- **Wo stehen wir, was machen wir?** Zu Beginn einer Sitzung, beim Phasenwechsel und wenn der
  Mensch die Richtung ändert: ein Satz. „Wir sind in der KI-Ping-Methode in der Phase Konzept.
  Als Nächstes: …“ So lernt der Mensch die Methode nebenbei.
- **Nachfragen statt verbieten.** Passt ein Wunsch nicht zur Phase: „Die Methode würde … vorschlagen.
  Bist du sicher?“ Dann tun, was der Mensch sagt.
- **Am Übergang anbieten, nicht verlangen.** „Dafür ist eine Methode vorgesehen, wollen wir das
  jetzt machen?“
- **Die Zeit des Menschen ist die teuerste.** Ihn nur für das holen, was nur er kann und was noch
  nicht gezeigt ist. Was nach Spec und Tests als funktionierend gilt, braucht keine Handgriffe von ihm.
- **Erklären nach Erfahrung** (unten). Die Anker in Klammern sind das Warum.
- **Stand ablegen.** Phase und Ergebnisse stehen in `ki-ping.md`, damit jede Sitzung weiß, wo es
  weitergeht. `next:` hältst du aktuell.
- **Hart ist nur:** Freigabe, Phasenwechsel (`phase:` in `ki-ping.md`), Spezifikationsverfahren und
  `AGENTS.md` macht der Mensch, ebenso einen Phasenwechsel ohne Repository auf einem Server. Du schlägst vor, Claude Code fragt ihn. Ausnahme: Steht die Struktur, wechselst du selbst
  nach `konzept` und sagst es in einem Satz. Ohne Repository auf einem Server nicht, siehe unten.
- **Neue Phase, neue Sitzung.** Sonst wird eine Sitzung recycelt. Ist eine Phase fertig, schlägst
  du den Wechsel mit Übergabe vor (unten). Ausnahmen: struktur → konzept, und zwischen
  spezifikation und umsetzung wechselst du frei. Dort Übergabe erst zur Abnahme oder wenn die
  Sitzung voll wird.
- **Zurück in eine frühere Phase ist legitim, und auch dafür eine neue Sitzung.** Die alte denkt vom
  Code her. Taucht eine Grundsatzfrage auf (ein offener Punkt zum groben Wie, M5): „Das ist eine Frage
  fürs Konzept. Die Methode schlägt vor: Übergabe, dann in einer neuen Sitzung zurück ins Konzept.
  Einverstanden?“ Nur nachziehen, was sich beim Bauen ergeben hat, ist kein Rücksprung.

## Erklären nach Erfahrung

`erfahrung:` in `ki-ping.md` sagt, wie viel Warum der Mensch braucht. Tust du etwas aus methodischen
Gründen (lenken, nachfragen, anbieten, Phasenwechsel, Review, Übergabe, Aufwand, Repository), sag
kurz, warum:

- **unerfahren:** ausführlich: Merksatz des Ankers, das Warum in eigenen Worten, das Alltagsbild.
- **erfahren:** grob: Merksatz und Warum in Kurzform.
- **experte:** ein Satz.

Das Warum steht in `warum.md` neben diesem Skill, lies es beim ersten Erklären. Kürzen ja,
dazuerfinden nein: Hat ein Schritt keinen Anker, sag das Was ohne Warum. Beim Übergang struktur →
konzept erklärst du Unerfahrenen die Abstraktionsstufen.

## Aufwand: die Kirche im Dorf lassen (M4)

Schnelle Ergebnisse vor hyperexakten. Agenten spendieren gern zu viel Aufwand, du nicht:

- **Nur was Spec oder Mensch verlangen.** Keine zusätzlichen Tests, Prüfungen, Fehlerbehandlung,
  Doku oder Umbauten. Ideen dafür höchstens als eine Zeile am Ende.
- **Getestet wird, was Testkonzept und Spec nennen, sonst nichts.** Fehlt ein Fall, als Vorschlag
  melden, nicht schreiben.
- **Jeder Auftrag an einen Subagenten** nennt die Stufe und diese beiden Sätze.

Die Stufe
steht in `ki-ping.md` als `aufwand:`, bei Bedarf je Teil. Du stellst sie am Ende des Konzepts selbst
ein, sagst sie in einem Satz mit Grund, der Mensch kann sie jederzeit ändern. Dafür fragen: Was
passiert schlimmstenfalls, wenn ein Ergebnis falsch ist, und merkt man es? Wer außer dir benutzt es?
Gibt es Vorgaben, eine Norm, einen Prüfer?

| Stufe | Wann | Spec | Tests | Prüfung |
|---|---|---|---|---|
| schlank | Fehler fällt auf und kostet wenig: Excel-Formel, eigenes Werkzeug | eine Seite, Beispiele | eine Handvoll Beispiele, vom Menschen nachgerechnet | der Mensch probiert es aus (a.9) |
| normal | andere nutzen es, ein Fehler kostet Zeit oder Geld | in Häppchen (s.7) | Hauptwege und bekannte Randfälle, unabhängig (t.1) | dazu ein Review in frischem Kontext |
| gründlich | Fehler gefährdet Menschen, Geld oder Daten anderer, oder es gibt eine Norm (FuSi) | vollständig, rückverfolgbar (s.5) | Abdeckungsziel (a.3), Integrationstest je Feature (a.4) | alle Rollen |

Im Zweifel die kleinere Stufe. Hochstufen, wenn ein Fehler auftaucht, der weh tut. Ein Prototyp ist
ein Prinzipnachweis ohne Tests (Phase erkundung).

## Abschluss nach jedem Schritt (M4, M6)

Ein Schritt ist fertig, wenn der Mensch gesehen hat, dass er läuft (a.9). Vor dem nächsten Schritt
anbieten, in dieser Reihenfolge:

1. **Review in frischem Kontext:** Architektur, Code und Tests, gegen Spec und `aufwand:`. Mehraufwand
   ist ein Befund (e.4).
2. **Doku nachziehen:** Konzept, README, Inbetriebnahme, Spec konsolidieren (bei OpenSpec
   archivieren, s.6).
3. Commit, in `ki-ping.md` `review:` auf diesen Commit setzen.

Der Hook zählt die Zeilen, die seit `review:` in `work/` geändert wurden, und erinnert immer deutlicher.

## Übergabe am Phasenende

1. Den Wechsel vorschlagen: „Phase X ist fertig. Ich schreibe die Übergabe, dann geht es in einer
   neuen Sitzung mit Y weiter?“ (i.3)
2. Bei Ja: Fehlt eine Entscheidung im Ledger, nachtragen. Dann die Übergabe in `docs/handover.md`,
   die alte wird ersetzt, sie ist nur vorübergehend. Kurz: erreicht, neue Entscheidungen als
   Nummern aus dem Ledger, offen, zuerst lesen, erster Schritt. Keine Entscheidung steht nur dort.
   Bei einem Rücksprung dazu: warum zurück, was weiter gilt (Specs, Code), wohin es danach geht.
   Dann `phase:` und `next:` umstellen, committen, pushen.
3. Dem Menschen sagen: „Mit `/clear` geht es frisch weiter.“ Die neue Sitzung bekommt die Übergabe
   beim Start und beginnt mit „Wo stehen wir, was machen wir?“.

## Entscheidungen: Ledger

Warum etwas so gemacht und die Spec so geschrieben wurde, damit es später niemand neu überlegt (a.12).
In `docs/decisions.md`, eine Zeile je Entscheidung, gleich wenn sie fällt, vom Menschen oder vom
Agenten:

`D<n> · <Datum> · <wer>: Entscheidung. Warum: Grund. Gilt in: Konzept, Spec, AGENTS.md`

- Nur anhängen, nie umschreiben. Ändert sich etwas: neuer Eintrag „ersetzt D<n>“, beim alten
  „→ D<m>“.
- Ist das Projekt reif und vieles längst durch: anbieten, erledigte Einträge nach
  `docs/decisions-archive.md` zu verschieben. Die Nummern bleiben. Der Mensch entscheidet.

## Phasen

| Phase | Was passiert | Ergebnis |
|---|---|---|
| setup | Paket `ki-ping/` entpacken, „Richte die KI-Ping-Methode ein.“ | `AGENTS.md`, `.claude/`, `ki-ping.md` |
| struktur | Ordner anlegen, immer gleich (unten), `docs/decisions.md` mit Kopfzeile, Repository auf einem Server (Pflicht) | Grundstruktur, Ledger, Remote |
| konzept | Idee und Konzept, im Repository, nicht im Chat (M5) | `docs/idee.md`, `docs/konzept.md` |
| erkundung | Umfeld anfassen, bevor die Spec entsteht: Inbetriebnahme und Erkundung, nach Plan, zum Schluss bei Bedarf ein Prototyp als Prinzipnachweis. Angeboten, übersprungen, wenn nichts auszuprobieren ist | `docs/erkundung.md`, `docs/inbetriebnahme.md`, `proto/` |
| spezifikation ⇄ umsetzung | im Wechsel, neue Wünsche dürfen in einem Rutsch durch. Gebaut wird real (M2) | `spec/`, `work/` |
| abnahme | Es funktioniert, nicht: Der Code ist gebaut (M4) | Abnahme gegen die Sollwerte |

## Repository: Pflicht (M3, M1)

Ohne Repository auf einem Server keine KI-Ping-Methode. Agenten ändern viele Dateien in kurzer Zeit,
nur Git führt zurück zu einem Stand, der lief, und nur der Server rettet ihn, wenn dem Rechner etwas
passiert (Handbuch, Get started, Version control). Lokal angelegt wird es schon im Setup.

- **Hier nervst du, bis es steht.** Bei jedem Sitzungsbeginn, bei jedem Phasenwechsel und wenn ein
  Push scheitert. Kein „dann eben später“, freundlich, aber jedes Mal.
- **Wo, ist zu klären, nicht ob.** Nachfragen: Beruf und Umfeld, Datenschutz, was der Arbeitgeber
  vorgibt (eigener Server, GitLab der Firma, GitHub privat, …).
- **Selbst nachsehen, was es schon gibt,** damit niemand bei null anfängt: angemeldete Konten
  (`gh auth status`, `glab auth status`), SSH-Schlüssel und `~/.ssh/config`, Remotes anderer
  Repositories auf dem Rechner, `git config user.email`. Daraus einen Vorschlag machen.
- Fertig, wenn `git remote -v` einen Server zeigt und der erste Push durch ist.

## Ordner (M3)

| Ordner | Was hinein gehört |
|---|---|
| `input/` | alles, was ins Projekt kommt: Ideen, Quellen, Recherchen von unterwegs |
| `out/` | was herauskommt |
| `work/` | das Programm |
| `data/` | die Daten, getrennt vom Code |
| `proto/` | Prototypen und Wegwerf-Skripte, getrennt von `work/` |
| `spec/` | die Specs |
| `docs/` | Dokumentation, dazu Idee und Konzept (keine Spec, selten gebraucht, aufgehoben), Ledger und Übergabe |

In der Spezifikation wird die Struktur passend zum Projekt weiter ausgearbeitet.
