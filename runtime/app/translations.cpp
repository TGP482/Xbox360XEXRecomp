// French, German, Italian and Spanish for the F10 panel, in its capitals
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>

#include "app/app.h"
#include "app/panel.h"

namespace app::panel {

namespace {

constexpr Phrase kPhrases[] = {
    {"RECOMP SETTINGS",
     {"PARAMÈTRES RECOMP", "RECOMP-EINSTELLUNGEN", "IMPOSTAZIONI RECOMP", "CONFIGURACIÓN DE RECOMP"}},
    {"SETTINGS", {"PARAMÈTRES", "EINSTELLUNGEN", "IMPOSTAZIONI", "CONFIGURACIÓN"}},
    {"DISPLAY", {"AFFICHAGE", "ANZEIGE", "VIDEO", "PANTALLA"}},
    {"GRAPHICS", {"GRAPHISMES", "GRAFIK", "GRAFICA", "GRÁFICOS"}},
    {"GENERAL", {"GÉNÉRAL", "ALLGEMEIN", "GENERALE", "GENERAL"}},
    {"INPUT DEVICES", {"PÉRIPHÉRIQUES", "EINGABEGERÄTE", "DISPOSITIVI DI INPUT", "DISPOSITIVOS DE ENTRADA"}},
    {"TEXTURES", {"TEXTURES", "TEXTUREN", "TEXTURE", "TEXTURAS"}},
    {"MONITOR", {"ÉCRAN", "MONITOR", "MONITOR", "MONITOR"}},
    {"DISPLAY MODE", {"MODE D'AFFICHAGE", "ANZEIGEMODUS", "MODALITÀ SCHERMO", "MODO DE PANTALLA"}},
    {"RESOLUTION", {"RÉSOLUTION", "AUFLÖSUNG", "RISOLUZIONE", "RESOLUCIÓN"}},
    {"RENDER RESOLUTION",
     {"RÉSOLUTION DE RENDU", "RENDER-AUFLÖSUNG", "RISOLUZIONE DI RENDERING", "RESOLUCIÓN DE RENDERIZADO"}},
    {"VERTICAL SYNC", {"SYNCHRO VERTICALE", "V-SYNC", "SINCRONIA VERTICALE", "SINCRONIZACIÓN VERTICAL"}},
    {"HDR OUTPUT", {"SORTIE HDR", "HDR-AUSGABE", "USCITA HDR", "SALIDA HDR"}},
    {"MAX FRAME RATE",
     {"IMAGES PAR SECONDE MAX.", "MAX. BILDRATE", "FRAME RATE MASSIMO", "FOTOGRAMAS POR SEGUNDO MÁX."}},
    {"FPS COUNTER", {"COMPTEUR D'IPS", "FPS-ANZEIGE", "CONTATORE FPS", "CONTADOR DE FPS"}},
    {"COLOUR BLIND MODE", {"MODE DALTONIEN", "FARBENBLINDMODUS", "MODALITÀ DALTONICI", "MODO DALTÓNICO"}},
    {"RENDERER", {"MOTEUR DE RENDU", "RENDERER", "RENDERER", "RENDERIZADOR"}},
    {"ANISOTROPIC FILTERING",
     {"FILTRAGE ANISOTROPE", "ANISOTROPE FILTERUNG", "FILTRO ANISOTROPICO", "FILTRADO ANISOTRÓPICO"}},
    {"PAUSE ON FOCUS LOSS",
     {"PAUSE EN ARRIÈRE-PLAN", "PAUSE IM HINTERGRUND", "PAUSA IN BACKGROUND", "PAUSA EN SEGUNDO PLANO"}},
    {"GAME VERSION", {"VERSION DU JEU", "SPIELVERSION", "VERSIONE DEL GIOCO", "VERSIÓN DEL JUEGO"}},
    {"FULL", {"COMPLÈTE", "VOLLVERSION", "COMPLETA", "COMPLETA"}},
    {"TRIAL", {"ESSAI", "TESTVERSION", "PROVA", "PRUEBA"}},
    {"LANGUAGE", {"LANGUE", "SPRACHE", "LINGUA", "IDIOMA"}},
    {"AUDIO OUTPUT", {"SORTIE AUDIO", "AUDIOAUSGABE", "USCITA AUDIO", "SALIDA DE AUDIO"}},
    {"MICROPHONE", {"MICROPHONE", "MIKROFON", "MICROFONO", "MICRÓFONO"}},
    {"PUSH TO TALK", {"APPUYER POUR PARLER", "PUSH-TO-TALK", "PREMI PER PARLARE", "PULSAR PARA HABLAR"}},
    {"PLAYER", {"JOUEUR", "SPIELER", "GIOCATORE", "JUGADOR"}},
    {"TEXTURE REPLACEMENT",
     {"REMPLACEMENT DES TEXTURES", "TEXTURERSETZUNG", "SOSTITUZIONE DELLE TEXTURE", "REEMPLAZO DE TEXTURAS"}},
    {"TEXTURE DUMPING",
     {"EXTRACTION DES TEXTURES", "TEXTUREXTRAKTION", "ESTRAZIONE DELLE TEXTURE", "EXTRACCIÓN DE TEXTURAS"}},
    {"DUMP FORMAT", {"FORMAT D'EXTRACTION", "EXTRAKTIONSFORMAT", "FORMATO DI ESTRAZIONE", "FORMATO DE EXTRACCIÓN"}},
    {"FULLSCREEN", {"PLEIN ÉCRAN", "VOLLBILD", "SCHERMO INTERO", "PANTALLA COMPLETA"}},
    {"BORDERLESS", {"FENÊTRÉ SANS BORDURE", "RANDLOSES FENSTER", "FINESTRA SENZA BORDI", "VENTANA SIN BORDES"}},
    {"WINDOWED", {"FENÊTRÉ", "FENSTER", "FINESTRA", "VENTANA"}},
    {"ON", {"OUI", "EIN", "SÌ", "SÍ"}},
    {"OFF", {"NON", "AUS", "NO", "NO"}},
    {"(DEFAULT)", {"(PAR DÉFAUT)", "(STANDARD)", "(PREDEFINITO)", "(POR DEFECTO)"}},
    {"(RESTART)", {"(REDÉMARRAGE)", "(NEUSTART)", "(RIAVVIO)", "(REINICIO)"}},
    {"(PRIMARY)", {"(PRINCIPAL)", "(PRIMÄR)", "(PRINCIPALE)", "(PRINCIPAL)"}},
    {"REFRESH RATE",
     {"FRÉQUENCE DE RAFRAÎCHISSEMENT", "BILDWIEDERHOLFREQUENZ", "FREQUENZA DI AGGIORNAMENTO",
      "FRECUENCIA DE ACTUALIZACIÓN"}},
    {"UNLIMITED", {"ILLIMITÉ", "UNBEGRENZT", "ILLIMITATO", "ILIMITADO"}},
    {"AUTOMATIC", {"AUTOMATIQUE", "AUTOMATISCH", "AUTOMATICO", "AUTOMÁTICO"}},
    {"ENGLISH", {"ANGLAIS", "ENGLISCH", "INGLESE", "INGLÉS"}},
    {"FRENCH", {"FRANÇAIS", "FRANZÖSISCH", "FRANCESE", "FRANCÉS"}},
    {"GERMAN", {"ALLEMAND", "DEUTSCH", "TEDESCO", "ALEMÁN"}},
    {"ITALIAN", {"ITALIEN", "ITALIENISCH", "ITALIANO", "ITALIANO"}},
    {"SPANISH", {"ESPAGNOL", "SPANISCH", "SPAGNOLO", "ESPAÑOL"}},
    {"2.0 STEREO", {"2.0 STÉRÉO", "2.0 STEREO", "2.0 STEREO", "2.0 ESTÉREO"}},
    {"5.1 SURROUND", {"5.1 SURROUND", "5.1 SURROUND", "5.1 SURROUND", "5.1 ENVOLVENTE"}},
    {"PROTANOPIA", {"PROTANOPIE", "PROTANOPIE", "PROTANOPIA", "PROTANOPÍA"}},
    {"DEUTERANOPIA", {"DEUTÉRANOPIE", "DEUTERANOPIE", "DEUTERANOPIA", "DEUTERANOPÍA"}},
    {"TRITANOPIA", {"TRITANOPIE", "TRITANOPIE", "TRITANOPIA", "TRITANOPÍA"}},
    {"SYSTEM DEFAULT",
     {"PAR DÉFAUT DU SYSTÈME", "SYSTEMSTANDARD", "PREDEFINITO DI SISTEMA", "PREDETERMINADO DEL SISTEMA"}},
    {"(UNPLUGGED)", {"(DÉBRANCHÉ)", "(ENTFERNT)", "(SCOLLEGATO)", "(DESCONECTADO)"}},
    {"NOT CONNECTED", {"NON CONNECTÉ", "NICHT VERBUNDEN", "NON COLLEGATO", "NO CONECTADO"}},
    {"DASHBOARD", {"TABLEAU DE BORD", "DASHBOARD", "DASHBOARD", "PANEL"}},
    {"ONLINE", {"EN LIGNE", "ONLINE", "ONLINE", "EN LÍNEA"}},
    {"PASSWORD", {"MOT DE PASSE", "PASSWORT", "PASSWORD", "CONTRASEÑA"}},
    {"FRIEND'S IP", {"IP DE L'AMI", "IP DES FREUNDES", "IP DELL'AMICO", "IP DEL AMIGO"}},
    {"CONNECT", {"SE CONNECTER", "VERBINDEN", "CONNETTI", "CONECTAR"}},
    {"DISCONNECT", {"SE DÉCONNECTER", "TRENNEN", "DISCONNETTI", "DESCONECTAR"}},
    {"PLAYERS", {"JOUEURS", "SPIELER", "GIOCATORI", "JUGADORES"}},
    {"LOOKING FOR PLAYERS", {"RECHERCHE DE JOUEURS", "SUCHE NACH SPIELERN", "RICERCA DI GIOCATORI", "BUSCANDO JUGADORES"}},
    {"The password needs 8 letters or more, a capital and a symbol",
     {"Mot de passe : au moins 8 lettres, une majuscule et un symbole",
      "Passwort: mindestens 8 Zeichen, Großbuchstabe und Sonderzeichen",
      "Password: almeno 8 lettere, una maiuscola e un simbolo",
      "Contraseña: al menos 8 letras, una mayúscula y un símbolo"}},
    {"Type the same password, and each other's IP over the internet",
     {"Saisissez le même mot de passe, et l'IP de l'autre par Internet",
      "Gleiches Passwort eingeben, im Internet auch die IP des anderen",
      "Inserite la stessa password, e su Internet l'IP dell'altro",
      "Escribid la misma contraseña, y por Internet la IP del otro"}},
    {"KEYBOARD", {"CLAVIER", "TASTATUR", "TASTIERA", "TECLADO"}},
    {"MOUSE AND KEYBOARD", {"SOURIS ET CLAVIER", "MAUS UND TASTATUR", "MOUSE E TASTIERA", "RATÓN Y TECLADO"}},
    {"MOUSE", {"SOURIS", "MAUS", "MOUSE", "RATÓN"}},
    {"HORIZONTAL SENSITIVITY",
     {"SENSIBILITÉ HORIZONTALE", "HORIZONTALE EMPFINDLICHKEIT", "SENSIBILITÀ ORIZZONTALE", "SENSIBILIDAD HORIZONTAL"}},
    {"VERTICAL SENSITIVITY",
     {"SENSIBILITÉ VERTICALE", "VERTIKALE EMPFINDLICHKEIT", "SENSIBILITÀ VERTICALE", "SENSIBILIDAD VERTICAL"}},
    {"STICK DEAD ZONE",
     {"ZONE MORTE DU STICK", "TOTZONE DES STICKS", "ZONA MORTA DELLA LEVETTA", "ZONA MUERTA DEL STICK"}},
    {"INVERT Y-AXIS", {"INVERSER L'AXE Y", "Y-ACHSE UMKEHREN", "INVERTI ASSE Y", "INVERTIR EJE Y"}},
    {"LEFT STICK UP", {"STICK GAUCHE HAUT", "LINKER STICK OBEN", "LEVETTA SINISTRA SU", "STICK IZQUIERDO ARRIBA"}},
    {"LEFT STICK DOWN", {"STICK GAUCHE BAS", "LINKER STICK UNTEN", "LEVETTA SINISTRA GIÙ", "STICK IZQUIERDO ABAJO"}},
    {"LEFT STICK LEFT",
     {"STICK GAUCHE GAUCHE", "LINKER STICK LINKS", "LEVETTA SINISTRA A SINISTRA", "STICK IZQUIERDO IZQUIERDA"}},
    {"LEFT STICK RIGHT",
     {"STICK GAUCHE DROITE", "LINKER STICK RECHTS", "LEVETTA SINISTRA A DESTRA", "STICK IZQUIERDO DERECHA"}},
    {"LEFT TRIGGER", {"GÂCHETTE GAUCHE", "LINKER TRIGGER", "GRILLETTO SINISTRO", "GATILLO IZQUIERDO"}},
    {"RIGHT TRIGGER", {"GÂCHETTE DROITE", "RECHTER TRIGGER", "GRILLETTO DESTRO", "GATILLO DERECHO"}},
    {"LEFT BUMPER",
     {"GÂCHETTE HAUTE GAUCHE", "LINKER BUMPER", "PULSANTE DORSALE SINISTRO", "BOTÓN SUPERIOR IZQUIERDO"}},
    {"RIGHT BUMPER",
     {"GÂCHETTE HAUTE DROITE", "RECHTER BUMPER", "PULSANTE DORSALE DESTRO", "BOTÓN SUPERIOR DERECHO"}},
    {"LEFT STICK CLICK",
     {"CLIC STICK GAUCHE", "LINKEN STICK DRÜCKEN", "PREMI LEVETTA SINISTRA", "PULSAR STICK IZQUIERDO"}},
    {"RIGHT STICK CLICK",
     {"CLIC STICK DROIT", "RECHTEN STICK DRÜCKEN", "PREMI LEVETTA DESTRA", "PULSAR STICK DERECHO"}},
    {"D-PAD UP", {"CROIX HAUT", "STEUERKREUZ OBEN", "CROCE DIREZIONALE SU", "CRUCETA ARRIBA"}},
    {"D-PAD DOWN", {"CROIX BAS", "STEUERKREUZ UNTEN", "CROCE DIREZIONALE GIÙ", "CRUCETA ABAJO"}},
    {"D-PAD LEFT", {"CROIX GAUCHE", "STEUERKREUZ LINKS", "CROCE DIREZIONALE SINISTRA", "CRUCETA IZQUIERDA"}},
    {"D-PAD RIGHT", {"CROIX DROITE", "STEUERKREUZ RECHTS", "CROCE DIREZIONALE DESTRA", "CRUCETA DERECHA"}},
    {"PRESS A KEY", {"APPUYEZ SUR UNE TOUCHE", "TASTE DRÜCKEN", "PREMI UN TASTO", "PULSA UNA TECLA"}},
    {"UNBOUND", {"NON ASSIGNÉ", "NICHT BELEGT", "NON ASSEGNATO", "SIN ASIGNAR"}},
    {"Press a key or button, Escape cancels",
     {"Appuyez sur une touche ou un bouton, Échap pour annuler", "Taste oder Maustaste drücken, Esc bricht ab",
      "Premi un tasto o un pulsante, Esc annulla", "Pulsa una tecla o un botón, Esc cancela"}},
    {"Right click or Delete clears the key",
     {"Clic droit ou Suppr pour effacer la touche", "Rechtsklick oder Entf löscht die Taste",
      "Clic destro o Canc per cancellare il tasto", "Clic derecho o Supr para borrar la tecla"}},
    {"CONTROLLER", {"MANETTE", "CONTROLLER", "CONTROLLER", "MANDO"}},
    {"ACHIEVEMENTS", {"SUCCÈS", "ERFOLGE", "OBIETTIVI", "LOGROS"}},
    {"Back", {"Retour", "Zurück", "Indietro", "Atrás"}},
    {"Defaults", {"Par défaut", "Standard", "Predefiniti", "Por defecto"}},
    {"Apply", {"Appliquer", "Übernehmen", "Applica", "Aplicar"}},
    {"NOT SUPPORTED", {"NON PRIS EN CHARGE", "NICHT UNTERSTÜTZT", "NON SUPPORTATO", "NO COMPATIBLE"}},
    {"JAPANESE", {"JAPONAIS", "JAPANISCH", "GIAPPONESE", "JAPONÉS"}},
    {"KOREAN", {"CORÉEN", "KOREANISCH", "COREANO", "COREANO"}},
    {"TRADITIONAL CHINESE",
     {"CHINOIS TRADITIONNEL", "CHINESISCH (TRADITIONELL)", "CINESE TRADIZIONALE", "CHINO TRADICIONAL"}},
    {"SIMPLIFIED CHINESE",
     {"CHINOIS SIMPLIFIÉ", "CHINESISCH (VEREINFACHT)", "CINESE SEMPLIFICATO", "CHINO SIMPLIFICADO"}},
    {"PORTUGUESE", {"PORTUGAIS", "PORTUGIESISCH", "PORTOGHESE", "PORTUGUÉS"}},
    {"POLISH", {"POLONAIS", "POLNISCH", "POLACCO", "POLACO"}},
    {"RUSSIAN", {"RUSSE", "RUSSISCH", "RUSSO", "RUSO"}},
    {"ACHIEVEMENT NOTIFICATION",
     {"NOTIFICATION DE SUCCÈS", "ERFOLGSBENACHRICHTIGUNG", "NOTIFICA OBIETTIVI", "NOTIFICACIÓN DE LOGROS"}},
    {"ACHIEVEMENT UNLOCKED",
     {"SUCCÈS DÉBLOQUÉ", "ERFOLG FREIGESCHALTET", "OBIETTIVO SBLOCCATO", "LOGRO DESBLOQUEADO"}},
    {"SECRET ACHIEVEMENT", {"SUCCÈS SECRET", "GEHEIMER ERFOLG", "OBIETTIVO SEGRETO", "LOGRO SECRETO"}},
    {"Unlock it to see what it is.",
     {"Débloquez-le pour le découvrir.", "Schalte ihn frei, um ihn zu sehen.", "Sbloccalo per scoprirlo.",
      "Desbloquéalo para verlo."}},
    {"OF", {"SUR", "VON", "DI", "DE"}},
    {"UNLOCKED", {"DÉBLOQUÉS", "FREIGESCHALTET", "SBLOCCATI", "DESBLOQUEADOS"}},
    {"LOCKED", {"VERROUILLÉS", "GESPERRT", "BLOCCATI", "BLOQUEADOS"}},
    {"Lock all achievements again? This can't be undone.",
     {"Verrouiller à nouveau tous les succès ? Cette action est irréversible.",
      "Alle Erfolge wieder sperren? Das kann nicht rückgängig gemacht werden.",
      "Bloccare di nuovo tutti gli obiettivi? Non si può annullare.",
      "¿Bloquear de nuevo todos los logros? No se puede deshacer."}},
    {"Reset * to default?",
     {"Rétablir les valeurs par défaut de * ?", "* auf Standard zurücksetzen?", "Ripristinare i valori predefiniti di *?",
      "¿Restablecer los valores predeterminados de *?"}},
    {"Reset", {"Rétablir", "Zurücksetzen", "Ripristina", "Restablecer"}},
    {"Cancel", {"Annuler", "Abbrechen", "Annulla", "Cancelar"}},
    {"PROFILES", {"PROFILS", "PROFILE", "PROFILI", "PERFILES"}},
    {"CREATE PROFILE", {"CRÉER UN PROFIL", "PROFIL ERSTELLEN", "CREA PROFILO", "CREAR PERFIL"}},
    {"SIGNED IN", {"CONNECTÉ", "ANGEMELDET", "CONNESSO", "CONECTADO"}},
    {"PROFILE NAME", {"NOM DU PROFIL", "PROFILNAME", "NOME DEL PROFILO", "NOMBRE DEL PERFIL"}},
};

using Phrases = std::unordered_map<std::string_view, const Phrase*>;

// a game's own go over the panel's
Phrases& Known() {
    static Phrases known = [] {
        Phrases all;
        for (const Phrase& p : kPhrases) all.emplace(p.english, &p);
        return all;
    }();
    return known;
}

// in Phrase::text for the language the game booted with, -1 for English
int Column() {
    switch (BootLanguage()) {
        case kFrench: return 0;
        case kGerman: return 1;
        case kItalian: return 2;
        case kSpanish: return 3;
        default: return -1;
    }
}

bool WordChar(char c) { return std::isalnum(uint8_t(c)) != 0; }

// the longest known phrase from i, which must start a word, and its end; null when none
const Phrase* Find(std::string_view text, size_t i, size_t& end) {
    if (i && WordChar(text[i - 1])) return nullptr;
    for (end = text.size(); end > i; end--) {
        if (end < text.size() && WordChar(text[end])) continue;
        auto it = Known().find(text.substr(i, end - i));
        if (it != Known().end()) return it->second;
    }
    return nullptr;
}

}  // namespace

void AddPhrases(std::span<const Phrase> phrases) {
    for (const Phrase& p : phrases) Known().insert_or_assign(p.english, &p);
}

std::string Translate(std::string_view english) {
    static const int column = Column();
    if (column < 0) return std::string(english);
    std::string out;
    for (size_t i = 0; i < english.size();) {
        size_t end = i;
        const Phrase* found = Find(english, i, end);
        if (!found) {
            out += english[i++];
            continue;
        }
        out += found->text[column];
        i = end;
    }
    return out;
}

}  // namespace app::panel
