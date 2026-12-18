# Schreibtisch-Dashboard fuer ESP32 3,5 Zoll

Die Firmware ist fuer das verifizierte Board `E32R35T (ESP32-32E, 3.5-Zoll
ST7796, XPT2046)` eingerichtet. Das Display hat 320 x 480 Pixel und wird im
Querformat mit 480 x 320 logischen Pixeln betrieben. Display und resistiver
Touchcontroller verwenden HSPI.

## Funktionen

- Dashboard mit Uhrzeit, Datum, Wetterort und aktuellen Wetterdaten
- Das Hintergrundbild wird auf das Displayformat angepasst und auf dem Dashboard
  angezeigt. Schwarze Schrift und helle transparente Flaechen sorgen fuer gute
  Lesbarkeit.
- Das Display bleibt dauerhaft aktiv und schaltet nicht nach einer
  Inaktivitaetszeit in einen Bildschirmschoner oder Schlafmodus.
- Faellige Erinnerungen erscheinen auf dem Dashboard. **X** erledigt nur das
  aktuelle Vorkommen; sie erscheinen wieder zur naechsten taeglichen,
  woechentlichen oder monatlichen Wiederholung. Die unteren
  Dashboard-Schaltflaechen fuehren zu Einstellungen, Kalender oder Erinnerungen.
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

Termine, Erinnerungen, WLAN-Zugangsdaten und Wetterort werden lokal im ESP32-NVS
gespeichert. WLAN wird direkt in den Einstellungen eingerichtet: **WLAN
suchen**, Netzwerk antippen, Passwort eingeben und verbinden. Es gibt kein
Web- oder Captive-Portal und keine separate Konfigurationsdatei. Der Wetterort
wird ebenfalls am Display unter **Einstellungen > Wetterort aendern** gesucht
und gespeichert. Wetter kommt ueber Open-Meteo; fuer Ortssuche und
Wetterabfrage wird eine Internetverbindung benoetigt.

## Bauen und flashen

1. VS Code mit der PlatformIO-Erweiterung installieren.
2. Diesen Projektordner in VS Code oeffnen.
3. Das Board mit einem USB-Datenkabel anschliessen.
4. In PlatformIO **Upload** auswaehlen.
5. Den seriellen Monitor mit 115200 Baud oeffnen.

Der Build laesst sich im Terminal mit `pio run` ausfuehren. Die fertige Firmware
liegt danach unter `.pio/build/desk-display/firmware.bin`.
