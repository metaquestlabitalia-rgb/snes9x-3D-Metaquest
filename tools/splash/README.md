# Titolo di apertura

`logo.py` disegna il logo "RETRO 16-BIT VR" con il nome della console sotto;
`mkheader.py` lo comprime nell'header che le app includono.

    python3 logo.py "MEGA DRIVE VERSION" md.png
    python3 mkheader.py md.png ../../megadrive/cpp/splash_logo.h 0 "Mega Drive"
    python3 logo.py "SNES VERSION" snes.png
    python3 mkheader.py snes.png ../../quest/cpp/splash_logo.h 2 SNES

Serve Pillow e il font Inter (InterDisplay). Il suono è generato dal codice
in `splash.cpp`; il numero dopo l'header sposta l'accordo di semitoni.
