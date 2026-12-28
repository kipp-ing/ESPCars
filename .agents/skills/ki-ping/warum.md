# Warum: die Anker der KI-Ping-Methode

Erzeugt aus ki-ping-schulung `methode/anker.md` mit `scripts/warum.py`, nicht von Hand ändern.
Quelle fürs Erklären (Skill, Erklären). Jans Worte; kürzen ja, dazuerfinden nein.

## Abstraktionsstufen

**Idee → Konzept → Spezifikation → Umsetzung.** Wo kommt die Spec her? Aus dem Konzept. Wo kommt das Konzept her? Aus der Idee. Die Spezifikation ist die Umsetzung deiner Idee, nicht die Idee selbst, sie ist wieder eine Abstraktionsstufe. Wer Stufen weglässt, vermischt Dinge. Die Frage dazu: Wer schreibt die Regeln für die Regeln?

## M1 · Deine Daten bleiben deine

- **Merksatz:** „Own your data. Wer die Daten hat, bestimmt, wo sie verarbeitet werden.“
- **Warum:** Own your data heißt: Habe nicht nur das Eigentum an deinen Daten, sondern besitze sie auch. Das ist ein Unterschied. Wer die Daten hat, bestimmt damit auch, wo und wie sie verarbeitet werden. Das Ausführen darf man auslagern, weil man es selbst in der Hand hat. In deinen Daten steckt das Wissen deiner Firma. Wenn die Daten ausgelagert werden, geht das Wissen verloren: Die Erfahrung sagt, dass es fast unmöglich ist, das Wissen, das man einem Dienstleister in der Cloud gegeben hat, heil, vollständig und korrekt zurückzugewinnen. Liegen deine Daten als Original immer bei dir und werden nur zur Verarbeitung ausgelagert, ist das ein Riesenunterschied: Das Ergebnis wird zu dir zurückgespielt, es bleibt deins.
- **Am Werkzeug gezeigt:** Claude in der App bietet viele Features, sehr praktisch und einfach, aber man ist an das Tool gebunden. Arbeite ich lokal in einem Repository, kann ich die Daten mit Claude Code weiterverarbeiten und meine eigenen Regeln definieren. Das Wissen, das Verarbeiten, alles bleibt meins.

## M2 · Nie ohne Spec

- **Merksatz:** „Die Spec ist die einzige Wahrheit.“
- **Warum:** Die Frage ist: Wo liegt deine Wahrheit über das, was du tun willst? Oft ist die Implementierung die Wahrheit. Ausführungsvorschriften sagen aber nur das Was, nie das Warum. Wer dann die Implementierung ändert, ändert die einzige Wahrheit, und wer den ursprünglichen Hintergrund nicht mehr kennt, macht sie kaputt, ohne es zu wissen. Das führt erfahrungsgemäß zu einem Drift: Die ursprüngliche Idee geht verloren, am Ende weiß ich nicht mehr, was ich tue, und ich kann das Wissen nicht mehr übergeben. Darum muss die Spezifikation die Wahrheit bleiben, als einzige Wahrheit. Und ohne Spezifikation lässt sich nichts nachweisen (M4): Wogegen soll ich denn nachweisen?
- **Am Alltag gezeigt:** Eine Formel in Excel. Sie wird angewendet, und wenn sie einem nicht gefällt, wird sie geändert. Warum es die Formel gibt, steht ohne Spezifikation nirgendwo. Wer sie ändert, ändert die einzige Wahrheit, und wer den Hintergrund nicht mehr weiß, macht sie kaputt, ohne es zu merken. Ultra gefährlich.

## M3 · Struktur, bevor es losgeht

- **Merksatz:** „Die Struktur ist der erste Prompt.“
- **Warum:** Ein Sprachmodell hat, so wie wir Menschen, ein begrenztes Kontextfenster. Wir können nicht alles gleichzeitig im Kopf haben, die Maschine nicht und der Mensch nicht. Ein Projekt passt nicht mehr in den Kontext, also muss sich der Agent zurechtfinden. Agenten lieben Struktur und müssen sie finden. Ist das Projekt sauber strukturiert, kostet das viel weniger, der Agent arbeitet nativ, und der Entwicklungsfortschritt wird viel schneller und viel besser, weil wir uns auf die eigentliche Arbeit konzentrieren können.
- **Grundlage:** Wir arbeiten nie ohne Repository. Dort legen wir die Struktur an. Das ist eine Grundlage, die sich bewährt hat, ohne sie ist alles sehr schlecht und schwierig. Agenten lieben Versionsverwaltung: Aus der Historie finden sie heraus, was geändert wurde und warum. Fehlt das Git, sucht der Agent danach, fühlt sich unwohl, fragt nach und ist irritiert. Auch das kostet Tokens.
- **Passend zum Projekt:** Ein Dashboard im Browser hat eine andere Struktur als eine App, ein Finanzassistent oder ein Reiseplaner. Etwas Ähnliches wurde auf der Welt aber schon einmal gemacht. Das Tolle an KI-Agenten: Wünscht man sich eine Struktur, bekommt man eine tolle Struktur. Dazu gehört auch, Code und Daten zu trennen.
- **Am Alltag gezeigt:** Ein Buch hat am Anfang eine Gliederung und am Ende ein Inhaltsverzeichnis. Das ist eine Struktur, und die brauchen wir in jedem Projekt.

## M4 · Aufschreiben und nachweisen

- **Merksatz:** „Schreib auf, was du tust, weis nach, dass du es getan hast.“
- **Warum:** Der Satz klingt einfach, aber man muss schauen, was er bedeutet. *Schreib auf, was du tust* heißt auch: Welche Regularien und Rahmenbedingungen gelten? Datenschutz, funktionale Sicherheit, Leistungsbeschreibung, Finanzen, was auch immer. Vom Konzept bis zur Spec steht drin, was mitgilt: Die mitgeltenden Unterlagen werden in die Struktur einsortiert, die relevanten markiert und in der Spezifikation verlinkt. Erst dann habe ich überhaupt eine Chance nachzuweisen, dass ich es getan habe: Im Testkonzept teste ich gegen genau das, was ich mir vorgenommen habe. Das Konzept wird aufgeschrieben, die Spezifikation auch, und die Abnahme ist der Nachweis.
- **Die Kirche im Dorf lassen:** Ein Produkt muss nicht ab Tag 1 alle Regeln erfüllen, es muss ab Tag 1 erst einmal funktionieren. Das ist ein Unterschied. Agenten möchten immer, dass alle Regeln erfüllt werden, weil sie Regeln lieben, ob es funktioniert, ist ihnen egal. Unsere Regel ist: Es muss funktionieren. Wir dürfen uns nicht darin verlaufen, nur aufzuschreiben, was wir tun, und dann nie fertig zu werden, weil wir uns so viele Vorgaben gemacht haben. Es muss handhabbar bleiben. Wie streng etwas zu nehmen ist, ergibt sich aus Konzept und Spec.
- **Verifizieren und validieren:** Verifizieren, dass es stimmt, kann man automatisiert, immer. Validieren, dass es tut, was wir haben wollten, ist eine menschliche Sache. Es fällt nicht weg, ist aber in jeder Phase agentisch unterstützbar. Damit ist auch das Schreckgespenst „Ich muss alles von Hand testen“ weg.
- **Wer prüft:** Auf keinen Fall darf der, der den Code schreibt, auch den Test schreiben.

## M5 · Kein Start ohne Konzept

- **Merksatz:** „Ohne Konzept fängt man nicht an. Punkt.“
- **Warum:** Fehlt das Konzept, ist die Idee weg. Ein Mensch wollte ein Problem lösen und hatte eine Idee, sonst hätte er es nicht gemacht, oder er hat einen Auftrag. Die Spec sind die Regeln. Wo kommen die Regeln dafür her? Aus dem Konzept. Und das Konzept? Aus der Idee.
- **Am Alltag gezeigt:** „Ich brauche einen Rechnungsprüfer.“ Das ist die Idee, ein Satz, die oberste Abstraktionsstufe. Dann brauche ich ein Konzept: In welchem Kontext brauche ich das?

## M6 · Was sich bewährt hat, gilt auch agentisch

- **Merksatz:** „Was sich in der echten Welt bewährt hat, funktioniert auch agentisch, meistens besser.“
- **Warum:** Das gilt für Strukturen und Methoden, in jeder Branche. Regelmäßige Code-Reviews waren in der voragentischen Zeit Pflicht und wurden von Menschen gemacht. Menschen sind nachweislich schlecht darin, lange Dinge zu prüfen, aber es hat sich trotzdem bewährt: Danach findet man eigentlich immer Fehler. Agentisch ist es exakt das Gleiche. Nur bleibt ein Agent, richtig aufgesetzt, sehr lange im Fokus und wird nicht müde. Er hat Context Rot, folgt dem Kontext irgendwann nicht mehr, aber das ist eine Frage der Methode. Ansonsten ist ein Agent viel zuverlässiger.
- **Am Alltag gezeigt:** Jemand nagelt sich für einen Finanzmathematiker eine Excel-Formel zusammen. Jemand anderes prüft nach, da steht garantiert Unsinn drin.
