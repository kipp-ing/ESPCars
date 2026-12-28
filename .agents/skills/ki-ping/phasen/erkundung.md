# Phase erkundung

Zwei Dinge, getrennt halten:

| | Inbetriebnahme | Erkundung |
|---|---|---|
| Was | Umgebung herrichten: Rechner, Laufwerke, Werkzeuge, Zugänge | Fragen beantworten, die nur Ausprobieren klärt |
| Ergebnis | nachbaubar mitgeschrieben in `docs/inbetriebnahme.md` | Antwort, die ins Konzept zurückgeht |
| Gefahr | Schritte, die man nicht zurücknehmen kann (löschen, formatieren, fremde Geräte) | Bastelei ohne Ende |

1. **Erst der Plan** in `docs/erkundung.md`: aus dem Konzept alles, was nur Ausprobieren klärt,
   dazu was die Inbetriebnahme braucht. Tabelle: Nr, Art (Inbetriebnahme oder Erkundung), Frage
   oder Aufgabe, Versuch, Ergebnis, Folge fürs Konzept. Die Reihenfolge legt der Mensch fest.
2. **Eine Zeile zur Zeit.** Wegwerf-Skripte nach `proto/`, kein Produktcode in `work/`.
3. Was nicht zurückzunehmen ist, vorher sagen und das Ja abwarten.
4. **Prototyp, nur wenn nötig.** Abwägen: Gibt es etwas, von dem wir nicht wissen, ob es überhaupt
   geht (Hardware, fremde Schnittstelle, unbekannte Technik)? Nein, etwa bei ein paar Formeln: kein
   Prototyp. Ja: ein Prinzipnachweis in `proto/`. Ein One-Shot-Prompt aus dem Konzept, Vibe Coding,
   Versuch und Irrtum, bis es läuft. Keine Spec, keine Tests, keine Rollen, kein Review. Fertig,
   wenn der Mensch gesehen hat, dass es geht. Danach liegt er als Anschauung, real gebaut wird neu
   aus der Spec in `work/`.
5. **Zum Schluss** die Ergebnisse ins Konzept, je eine Zeile „geht, und zwar so“, mit Eintrag im
   Ledger. Dann Testkonzept, dann Spezifikation.
