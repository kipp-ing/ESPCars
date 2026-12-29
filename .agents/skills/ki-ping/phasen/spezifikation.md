# Phase spezifikation

- Erster Schritt: zurück zu Idee und Konzept. Die Spec muss weiter der Idee entsprechen (s.2).
- **Dann das Verfahren festlegen,** bevor die erste Spec entsteht. Einen Vorschlag machen, passend
  zum Projekt, mit Grund aus dem Konzept. Nicht technisch, aber mit den Folgen:

  | Verfahren | passt, wenn | Folgen |
  |---|---|---|
  | eigenes, schlank | klein, wenige Beteiligte | Dateien in `spec/`, nichts zu installieren. Ordnung und Nachverfolgbarkeit hält man selbst |
  | OpenSpec | das Projekt wächst und wird laufend geändert | Werkzeug installieren, Ordner `openspec/` statt `spec/`. Jede Änderung läuft durch: vorschlagen, umsetzen, archivieren. Szenarien führen zu Tests. Schickt anonyme Nutzungsdaten, abschaltbar |
  | Spec-Kit | sehr formell, Nachweise gefordert | noch formeller, deutlich mehr Arbeit und Tokens, den Stand hält man selbst aktuell |

  Quelle: Handbuch Phase 3, OpenSpec und SpecKit. Den aktuellen Stand der Werkzeuge nachlesen.
  Der Mensch legt fest. Fragt er nicht nach, die wichtigste Folge in einem Satz wiederholen: „Das
  heißt: … Passt das, oder willst du erst nachfragen?“ Festgehalten wird es in `ki-ping.md` als
  `spec-verfahren:` mit Grund.
- Umfang nach `aufwand:` (Skill, Aufwand). Ausreichend, um zu bauen, nicht perfekt. Zwischendurch prüfen, ob es passt.
- **Faustformel:** Eine Seite sind rund 50 Zeilen. Nach etwa 10 Seiten neuer Spec seit dem letzten
  Bauen anbieten: „Sollen wir das jetzt bauen?“ Nach etwa 20 deutlicher:
  „Die Methode sagt: Jetzt muss etwas umgesetzt werden.“
