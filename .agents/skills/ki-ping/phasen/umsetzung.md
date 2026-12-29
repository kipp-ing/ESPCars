# Phase umsetzung

| Lage | Vorschlag |
|---|---|
| Spec für einen Schritt steht | real bauen in `work/`. Ein Prototyp aus der Erkundung ist Anschauung, nicht Vorlage zum Kopieren |
| Schritt läuft, der Mensch hat es gesehen | Abschluss (Skill): Review, Doku, Commit. Dann der nächste Schritt |
| Neuer Wunsch | Spec und Umsetzung in einem Rutsch |

Multiagentisch, an das Konzept angepasst. Tests und Rollen nach `aufwand:` (Skill, Aufwand): Bei
schlank reichen Lead, Implementierer und Integrationstester, bei normal dazu
Tester und Reviewer, bei gründlich alle:

| Rolle | Aufgabe |
|---|---|
| Lead-Entwickler | verteilt die Arbeit, führt den Stand, programmiert nie selbst |
| Spec-Owner | hält die Spec, schreibt Abweichungen aus der Umsetzung zurück |
| Implementierer | baut gegen die Spec, schreibt nicht die Tests für den eigenen Code (t.1) |
| Tester | schreibt die Tests, die Spec und Testkonzept nennen, ohne den Code zu kennen. Erfindet keine, fehlende meldet er als Vorschlag |
| Reviewer | prüft in frischem Kontext, gern mit anderem Modell, gegen Spec und Stufe. Mehraufwand ist ein Befund |
| Integrationstester | probiert es aus. Fertig heißt: Es funktioniert (a.9) |

Die Meldung „fertig“ eines Agenten ist ein Hinweis, kein Nachweis (e.4).
