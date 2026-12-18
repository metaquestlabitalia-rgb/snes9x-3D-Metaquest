Chiave di debug fissa usata dalle compilazioni su GitHub Actions.

Senza, ogni compilazione genererebbe una chiave nuova e Android rifiuterebbe
di installare un aggiornamento sopra la versione precedente: bisognerebbe
disinstallare ogni volta, perdendo ROM, salvataggi e impostazioni che stanno
nella cartella dell'app. È una normale chiave di debug (password `android`),
non serve a nient'altro.
