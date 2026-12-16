# Schreibtisch-Dashboard fuer ESP32 3,5 Zoll

Die Firmware ist fuer das im Produktbild vermutete Board `ESP32-3248S035R`
eingerichtet: 320 x 480 Pixel, resistiver Touch, ST7796-Display und
XPT2046-Touchcontroller. Die Oberflaeche wird im Querformat (480 x 320)
angezeigt. Das genaue Platinenmodell muss nach Erhalt des Geraets noch mit dem
Aufdruck auf der Platine abgeglichen werden.

## Funktionen

- Dashboard mit Uhrzeit, Datum, Wetterort und aktuellen Wetterdaten
- Das Hintergrundbild wird auf das Displayformat angepasst und auf Dashboard
  sowie Bildschirmschoner angezeigt. Schwarze Schrift und helle transparente
  Flaechen sorgen fuer gute Lesbarkeit.
- Bildschirmschoner nach 30 Sekunden ohne Beruehrung; verwendet dieselbe
  Uhr-, Datum- und Wetteransicht wie das Dashboard, zeigt aber keine Termine.
  Faellige Erinnerungen erscheinen auf der rechten Seite und koennen direkt
  angetippt werden. Die Erinnerung ist dann fuer den heutigen Tag erledigt und
  erscheint wieder zur naechsten taeglichen, woechentlichen oder monatlichen
  Wiederholung.
- Ein beliebiger Bereich ausser einer Erinnerung beendet den Bildschirmschoner
  und oeffnet das normale Dashboard. Die unteren Dashboard-Schaltflaechen fuehren
  zu Einstellungen, Kalender oder Erinnerungen.
- Wetterort kann jederzeit am Touchdisplay geaendert werden
- WLAN-Suche mit Signalstaerke; Netzwerk antippen, Passwort eingeben und
  verbinden
- Kalender fuer bis zu 12 lokal gespeicherte Termine mit Datum, Uhrzeit und
  Titel; Termine lassen sich in der Liste mit **X** loeschen. Heutige Termine
  erscheinen im Dashboard
- Bis zu 8 Erinnerungen, taeglich, an einem gewaehlten Wochentag oder an einem
  gewaehlten Monatstag wiederholbar; sie erscheinen ab 04:00 Uhr am passenden
  Tag im Dashboard. **X** erledigt nur das aktuelle Vorkommen; die Erinnerung
  bleibt fuer die naechste Wiederholung gespeichert. Nicht vorhandene
  Monatstage (z. B. der 31. Februar) werden am letzten Monatstag angezeigt
- Bluetooth-LE-Suche: zeigt Namen, Adresse und Signalstaerke gefundener
  Geraete; es wird nicht gekoppelt oder verbunden

Termine, Erinnerungen und WLAN-Zugangsdaten werden lokal im ESP32-NVS
gespeichert. Wetter kommt ueber Open-Meteo; fuer die Ortssuche und
Wetterabfrage wird eine Internetverbindung benoetigt.

## Bauen und flashen

1. VS Code mit der PlatformIO-Erweiterung installieren.
2. Diesen Projektordner in VS Code oeffnen.
3. Das Board mit einem USB-Datenkabel anschliessen.
4. In PlatformIO **Upload** auswaehlen.
5. Den seriellen Monitor mit 115200 Baud oeffnen.

Der Build laesst sich auch im Terminal mit `python3 -m platformio run`
ausfuehren. Ein Flashen auf echte Hardware war hier noch nicht moeglich.
