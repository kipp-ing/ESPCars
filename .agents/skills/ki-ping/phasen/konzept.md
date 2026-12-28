# Phase konzept

- Erst die Idee in einem Satz (`docs/idee.md`). Dann das Konzept: was und warum, in welchem Kontext,
  welche Rahmenbedingungen gelten (gelten heißt nicht: alle ab Tag 1).
- **Und grob, wie:** woraus es besteht, wo es läuft, woher die Daten kommen und wohin sie gehen,
  mit welcher Technik. Das genaue Wie (Befehle, Formate, Protokoll) kommt in die Spec.
- Kein Code, keine Code-Beispiele (c.1). Driftet es Richtung Umsetzung: zurück ins Konzept (c.3).
- Je Technologie fragen: verstanden, Lizenz geklärt, Alternativen geprüft (c.4).
- Das Konzept nennt die Werkzeuge für Codequalität (Linter, Formatierer, Typchecker,
  Komplexität) und wie getestet wird (c.5).
- Lesbar in ein bis zwei Minuten. Gründe der Entscheidungen festhalten.
- Quellen und Recherchen nach `input/`.

**Haltepunkt, bevor du den Roast anbietest.** Frag selbst: „Wir wissen, was wir wollen. Wissen wir
auch, wie, im Groben?“ Dann prüfen, alles muss Ja sein:

1. Idee und Weg zur Umsetzung (das grobe Wie) stehen.
2. Technik gewählt und verstanden (c.4).
3. Werkzeuge für Codequalität benannt.
4. Testen verankert (c.5).
5. Keine Grundsatzfrage mehr offen. Offene Punkte zum Wie sind Grundsatzfragen.
6. Aufwand eingeschätzt und in `ki-ping.md` als `aufwand:` eingetragen (Skill, Aufwand).

Ist etwas Nein: sagen, was fehlt, mit Vorschlag, und weiter im Konzept.

**Am Ende des Konzepts anbieten:**
1. „Hast du schon geroastet? Was musst du noch machen?“ Roast in frischem Kontext, also ein
   Sub-Agent, der nur `docs/` liest (c.6). Fertig, wenn nur noch Kleinigkeiten offen sind.
2. Gibt es etwas, das nur Ausprobieren klärt, oder muss eine Umgebung hergerichtet werden:
   „Das ist Erkundung. Sollen wir erst den Plan machen?“ → Phase `erkundung`.
3. Danach: „Das Testkonzept muss auch noch abgelegt werden.“ Sollwerte und Randfälle liefert der
   Mensch aus seiner Praxis. Dann Spezifikation.

Kippt das Gespräch im Konzept ins Ausprobieren (Rechner anschauen, installieren, messen): nicht
einfach loslegen, sondern Punkt 2 anbieten.
