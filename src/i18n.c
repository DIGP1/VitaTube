#include "i18n.h"
#include "log.h"

#include <psp2/apputil.h>
#include <psp2/system_param.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static I18nLang s_sys_lang = I18N_LANG_EN;
static I18nLang s_active_lang = I18N_LANG_EN;
static int s_auto_mode = 1;

static const char * const s_lang_codes[I18N_LANG_COUNT] = {
    "es", "en", "pt", "fr", "de", "it", "ru", "ja"
};

static const char * const s_lang_names[I18N_LANG_COUNT] = {
    "Espanol",
    "English",
    "Portugues",
    "Francais",
    "Deutsch",
    "Italiano",
    "Русский",
    "日本語"
};

static const char * const s_strings[I18N_LANG_COUNT][STR_COUNT] = {
    /* ======================== ESPANOL (ES) ======================== */
    [I18N_LANG_ES] = {
        [STR_NAV_HOME]                = "Inicio",
        [STR_NAV_SHORTS]              = "Shorts",
        [STR_NAV_TRENDING]            = "Tendencias",
        [STR_NAV_SUBSCRIPTIONS]       = "Suscripciones",
        [STR_NAV_LIBRARY]             = "Biblioteca",
        [STR_NAV_SETTINGS]            = "Configuracion",
        [STR_SEARCH_PLACEHOLDER]      = "Buscar",
        [STR_SEARCH_RESULTS]          = "Resultados de busqueda",
        [STR_REGION_FMT]              = "Region: %s",

        [STR_KEY_SPACE]               = "ESPACIO",
        [STR_KEY_DELETE]              = "BORRAR",
        [STR_KEY_SEARCH]              = "BUSCAR",
        [STR_SEARCH_RECOMMENDED]      = "De las busquedas recomendadas",
        [STR_SEARCH_WATCH_AGAIN]      = "Ver de nuevo",
        [STR_SEARCH_NO_HISTORY]       = "Aun no tienes videos vistos recientemente",
        [STR_SEARCH_LOADING_REC]      = "Cargando recomendaciones...",
        [STR_SEARCH_TYPE_HINT]        = "Escribe para buscar",
        [STR_SEARCH_SEARCHING]        = "Buscando...",
        [STR_SEARCH_LOADING_THUMBS]   = "Cargando miniaturas...",
        [STR_SEARCH_CLOSED]           = "Resultados cerrados",
        [STR_SEARCH_CANCELLED]        = "Busqueda cancelada",
        [STR_SEARCH_READY]            = "Resultados listos",

        [STR_SET_TITLE]               = "Configuracion",
        [STR_SET_QUALITY]             = "Calidad de video",
        [STR_SET_AUTOPLAY]            = "Reproducir automaticamente",
        [STR_SET_LANGUAGE]            = "Idioma",
        [STR_SET_THEME]               = "Tema",
        [STR_SET_THEME_DARK]          = "Oscuro",
        [STR_SET_ACCOUNT]             = "Cuenta de Google OAuth 2.0",
        [STR_SET_ACCOUNT_CONNECTED]   = "Conectada (X)",
        [STR_SET_ACCOUNT_SIGNIN]      = "Iniciar sesion (X)",
        [STR_SET_SAVED_AUTO]          = "Configuracion guardada automaticamente",
        [STR_YES]                     = "Si",
        [STR_NO]                      = "No",
        [STR_AUTO]                    = "Auto",
        [STR_STATUS_QUALITY_UPD]      = "Calidad actualizada",
        [STR_STATUS_AUTOPLAY_ON]      = "Autoplay activado",
        [STR_STATUS_AUTOPLAY_OFF]     = "Autoplay desactivado",
        [STR_STATUS_LANG_UPD]         = "Idioma actualizado",
        [STR_STATUS_DARK_ONLY]        = "Solo tema oscuro disponible",

        [STR_SUBS_EMPTY_TITLE]        = "Aun no tienes suscripciones ni sesion iniciada",
        [STR_SUBS_EMPTY_SUB]          = "Suscribete en Shorts o presiona X para vincular cuenta",
        [STR_SUBS_LOADING]            = "Cargando suscripciones...",
        [STR_SUBS_NO_VIDEOS_TITLE]    = "No hay videos recientes en tus suscripciones",
        [STR_SUBS_NO_VIDEOS_SUB]      = "Suscribete a canales o vincula Google OAuth",
        [STR_HIST_EMPTY_TITLE]        = "El historial de videos esta vacio",
        [STR_HIST_EMPTY_SUB]          = "Los videos que reproduzcas apareceran aqui",
        [STR_HIST_CLEARED]            = "Historial borrado",
        [STR_SELECT_VIDEO_HINT]       = "Selecciona un video con [X]",
        [STR_LOADING_HOME]            = "Cargando Inicio...",
        [STR_LOADING_TRENDING]        = "Cargando Tendencias...",
        [STR_LOADING_SHORTS]          = "Cargando Shorts...",
        [STR_LOADING_MORE]            = "Cargando mas videos...",
        [STR_LOADING_WORD]            = "Cargando",
        [STR_NO_VIDEO_AVAILABLE]      = "No hay video disponible",
        [STR_CONSULTING_STREAMS]      = "Consultando streams...",

        [STR_HINT_SETTINGS]           = "[D] Navegar    [X] Cambiar ajuste    [O] Volver",
        [STR_HINT_SUBS_LOGIN]         = "[X] Iniciar sesion    [D] Navegar    [O] Volver",
        [STR_HINT_HISTORY]            = "[D] Navegar    [X] Reproducir    [S] Borrar historial    [O] Volver",
        [STR_HINT_MAIN]               = "[D] Navegar    [X] Seleccionar    [SEL] Buscar    [O] Volver",
        [STR_HINT_SEARCH_SCREEN]      = "[D] Navegar    [X] Seleccionar    [S] Borrar    [STA] Buscar    [O] Volver",

        [STR_PLAYER_DESC]             = "Descripcion",
        [STR_PLAYER_SUBSCRIBE]        = "Suscribirse",
        [STR_PLAYER_SUBSCRIBED]       = "Suscrito",
        [STR_PLAYER_LIVE_BADGE]       = "EN VIVO",
        [STR_PLAYER_LIVE_WORD]        = "En vivo",
        [STR_PLAYER_VIEWS]            = "vistas",
        [STR_PLAYER_VIEWERS]          = "espectadores",
        [STR_PLAYER_VIEWS_LONG]       = "visualizaciones",
        [STR_PLAYER_VIDEO_INFO]       = "Informacion del video",
        [STR_PLAYER_COMMENTS]         = "Comentarios",
        [STR_PLAYER_COMMENTS_LOADING] = "Cargando comentarios...",
        [STR_PLAYER_COMMENTS_EMPTY]   = "No hay comentarios disponibles",
        [STR_PLAYER_CLOSE_HINT]       = "[X] o [O] para cerrar",
        [STR_PLAYER_GO_CHANNEL]       = "Ir al canal",
        [STR_PLAYER_PLAY]             = "Reproducir",
        [STR_PLAYER_STOPPED]          = "Video detenido",
        [STR_PLAYER_LOADING_STREAM]   = "Cargando stream",
        [STR_PLAYER_LOADING_BUFFER]   = "Cargando buffer...",
        [STR_PLAYER_STARTING]         = "Iniciando reproduccion...",
        [STR_PLAYER_ERR_VIDEO]        = "Error al cargar el video",
        [STR_PLAYER_ERR_LIVE]         = "Error al cargar el directo",
        [STR_PLAYER_RETRY]            = "Reintentar",
        [STR_PLAYER_BACK]             = "Volver",

        [STR_PSET_QUALITY]            = "Calidad",
        [STR_PSET_QUALITY_TITLE]      = "Calidad de video",
        [STR_PSET_LIST_HINT]          = "([X] Lista)",
        [STR_PSET_AUDIO]              = "Pista de audio",
        [STR_PSET_AUDIO_DEFAULT]      = "Predeterminado",
        [STR_PSET_AUDIO_ONLY_DEFAULT] = "Solo audio predeterminado disponible",
        [STR_PSET_AUDIO_LANGS_WORD]   = "idiomas",
        [STR_PSET_SUBS]               = "Subtitulos",
        [STR_PSET_SUBS_OFF]           = "Desactivados",
        [STR_PSET_SUBS_AVAIL_WORD]    = "disponibles",
        [STR_PSET_SUBS_LOADING]       = "Cargando subtitulos...",
        [STR_PSET_SUBS_NONE_HINT]     = "Este video no tiene subtitulos    [O] Volver",
        [STR_PSET_SUBS_UNAVAIL]       = "No disponibles",
        [STR_PSET_TIME]               = "Tiempo de reproduccion",
        [STR_PSET_CURRENT]            = "Actual",
        [STR_PSET_SUBMENU_HINT]       = "[D] Elegir    [X] Aplicar    [O] Volver",
        [STR_PSET_MAIN_HINT]          = "[D] Navegar    [X] Abrir / Reiniciar    [O] Volver",

        [STR_CH_LIVE]                 = "En vivo",
        [STR_CH_VIDEOS]               = "Videos",
        [STR_CH_POSTS]                = "Publicaciones",
        [STR_CH_SHORTS]               = "Shorts",
        [STR_CH_MORE_VIDEOS]          = "Mas videos",
        [STR_CH_LOADING]              = "Cargando canal...",
        [STR_CH_VIEW_DESC]            = "Ver descripcion",
        [STR_CH_CLOSE]                = "[O] Cerrar",
        [STR_CH_FOOTER_HINT]          = "[D] Navegar    [X] Abrir    [S] Descripcion    [O] Volver",

        [STR_OAUTH_TITLE]             = "Cuenta de YouTube (Google OAuth 2.0)",
        [STR_OAUTH_ACTIVE]            = "Estado: Sesion activa y sincronizada con InnerTube",
        [STR_OAUTH_SIGNOUT]           = "[X] Cerrar sesion",
        [STR_OAUTH_CONNECTING]        = "Conectando con Google OAuth 2.0...",
        [STR_OAUTH_STEP1]             = "1. En tu telefono o PC, abre el navegador y entra a:",
        [STR_OAUTH_STEP2]             = "2. Introduce el siguiente codigo de vinculacion:",
        [STR_OAUTH_INTRO]             = "Inicia sesion con tu cuenta de Google usando tu telefono",
        [STR_OAUTH_GENERATE]          = "[X] Generar codigo de vinculacion",
        [STR_OAUTH_FOOTER]            = "[X] Vincular / Accion     [O] Cancelar y volver al inicio",

        [STR_TAG_ORIGINAL]            = "Original",
        [STR_TAG_DUBBED]              = "Doblado",
        [STR_TAG_AUTO]                = "Auto",
        [STR_TAG_TRANSLATED]          = "traducido",
    },

    /* ======================== ENGLISH (EN) ======================== */
    [I18N_LANG_EN] = {
        [STR_NAV_HOME]                = "Home",
        [STR_NAV_SHORTS]              = "Shorts",
        [STR_NAV_TRENDING]            = "Trending",
        [STR_NAV_SUBSCRIPTIONS]       = "Subscriptions",
        [STR_NAV_LIBRARY]             = "Library",
        [STR_NAV_SETTINGS]            = "Settings",
        [STR_SEARCH_PLACEHOLDER]      = "Search",
        [STR_SEARCH_RESULTS]          = "Search results",
        [STR_REGION_FMT]              = "Region: %s",

        [STR_KEY_SPACE]               = "SPACE",
        [STR_KEY_DELETE]              = "DELETE",
        [STR_KEY_SEARCH]              = "SEARCH",
        [STR_SEARCH_RECOMMENDED]      = "From recommended searches",
        [STR_SEARCH_WATCH_AGAIN]      = "Watch again",
        [STR_SEARCH_NO_HISTORY]       = "No recently watched videos yet",
        [STR_SEARCH_LOADING_REC]      = "Loading recommendations...",
        [STR_SEARCH_TYPE_HINT]        = "Type to search",
        [STR_SEARCH_SEARCHING]        = "Searching...",
        [STR_SEARCH_LOADING_THUMBS]   = "Loading thumbnails...",
        [STR_SEARCH_CLOSED]           = "Results closed",
        [STR_SEARCH_CANCELLED]        = "Search cancelled",
        [STR_SEARCH_READY]            = "Results ready",

        [STR_SET_TITLE]               = "Settings",
        [STR_SET_QUALITY]             = "Video quality",
        [STR_SET_AUTOPLAY]            = "Autoplay",
        [STR_SET_LANGUAGE]            = "Language",
        [STR_SET_THEME]               = "Theme",
        [STR_SET_THEME_DARK]          = "Dark",
        [STR_SET_ACCOUNT]             = "Google OAuth 2.0 Account",
        [STR_SET_ACCOUNT_CONNECTED]   = "Connected (X)",
        [STR_SET_ACCOUNT_SIGNIN]      = "Sign in (X)",
        [STR_SET_SAVED_AUTO]          = "Settings are saved automatically",
        [STR_YES]                     = "Yes",
        [STR_NO]                      = "No",
        [STR_AUTO]                    = "Auto",
        [STR_STATUS_QUALITY_UPD]      = "Quality updated",
        [STR_STATUS_AUTOPLAY_ON]      = "Autoplay enabled",
        [STR_STATUS_AUTOPLAY_OFF]     = "Autoplay disabled",
        [STR_STATUS_LANG_UPD]         = "Language updated",
        [STR_STATUS_DARK_ONLY]        = "Only dark theme available",

        [STR_SUBS_EMPTY_TITLE]        = "No subscriptions or active session yet",
        [STR_SUBS_EMPTY_SUB]          = "Subscribe on Shorts or press X to link account",
        [STR_SUBS_LOADING]            = "Loading subscriptions...",
        [STR_SUBS_NO_VIDEOS_TITLE]    = "No recent videos in your subscriptions",
        [STR_SUBS_NO_VIDEOS_SUB]      = "Subscribe to channels or link Google OAuth",
        [STR_HIST_EMPTY_TITLE]        = "Watch history is empty",
        [STR_HIST_EMPTY_SUB]          = "Videos you watch will appear here",
        [STR_HIST_CLEARED]            = "History cleared",
        [STR_SELECT_VIDEO_HINT]       = "Select a video with [X]",
        [STR_LOADING_HOME]            = "Loading Home...",
        [STR_LOADING_TRENDING]        = "Loading Trending...",
        [STR_LOADING_SHORTS]          = "Loading Shorts...",
        [STR_LOADING_MORE]            = "Loading more videos...",
        [STR_LOADING_WORD]            = "Loading",
        [STR_NO_VIDEO_AVAILABLE]      = "No video available",
        [STR_CONSULTING_STREAMS]      = "Fetching streams...",

        [STR_HINT_SETTINGS]           = "[D] Navigate    [X] Change setting    [O] Back",
        [STR_HINT_SUBS_LOGIN]         = "[X] Sign in    [D] Navigate    [O] Back",
        [STR_HINT_HISTORY]            = "[D] Navigate    [X] Play    [S] Clear history    [O] Back",
        [STR_HINT_MAIN]               = "[D] Navigate    [X] Select    [SEL] Search    [O] Back",
        [STR_HINT_SEARCH_SCREEN]      = "[D] Navigate    [X] Select    [S] Delete    [STA] Search    [O] Back",

        [STR_PLAYER_DESC]             = "Description",
        [STR_PLAYER_SUBSCRIBE]        = "Subscribe",
        [STR_PLAYER_SUBSCRIBED]       = "Subscribed",
        [STR_PLAYER_LIVE_BADGE]       = "LIVE",
        [STR_PLAYER_LIVE_WORD]        = "Live",
        [STR_PLAYER_VIEWS]            = "views",
        [STR_PLAYER_VIEWERS]          = "watching",
        [STR_PLAYER_VIEWS_LONG]       = "views",
        [STR_PLAYER_VIDEO_INFO]       = "Video information",
        [STR_PLAYER_COMMENTS]         = "Comments",
        [STR_PLAYER_COMMENTS_LOADING] = "Loading comments...",
        [STR_PLAYER_COMMENTS_EMPTY]   = "No comments available",
        [STR_PLAYER_CLOSE_HINT]       = "[X] or [O] to close",
        [STR_PLAYER_GO_CHANNEL]       = "Go to channel",
        [STR_PLAYER_PLAY]             = "Play",
        [STR_PLAYER_STOPPED]          = "Video stopped",
        [STR_PLAYER_LOADING_STREAM]   = "Loading stream",
        [STR_PLAYER_LOADING_BUFFER]   = "Buffering...",
        [STR_PLAYER_STARTING]         = "Starting playback...",
        [STR_PLAYER_ERR_VIDEO]        = "Failed to load video",
        [STR_PLAYER_ERR_LIVE]         = "Failed to load live stream",
        [STR_PLAYER_RETRY]            = "Retry",
        [STR_PLAYER_BACK]             = "Back",

        [STR_PSET_QUALITY]            = "Quality",
        [STR_PSET_QUALITY_TITLE]      = "Video quality",
        [STR_PSET_LIST_HINT]          = "([X] List)",
        [STR_PSET_AUDIO]              = "Audio track",
        [STR_PSET_AUDIO_DEFAULT]      = "Default",
        [STR_PSET_AUDIO_ONLY_DEFAULT] = "Only default audio available",
        [STR_PSET_AUDIO_LANGS_WORD]   = "languages",
        [STR_PSET_SUBS]               = "Subtitles",
        [STR_PSET_SUBS_OFF]           = "Off",
        [STR_PSET_SUBS_AVAIL_WORD]    = "available",
        [STR_PSET_SUBS_LOADING]       = "Loading subtitles...",
        [STR_PSET_SUBS_NONE_HINT]     = "No subtitles available    [O] Back",
        [STR_PSET_SUBS_UNAVAIL]       = "Unavailable",
        [STR_PSET_TIME]               = "Playback time",
        [STR_PSET_CURRENT]            = "Active",
        [STR_PSET_SUBMENU_HINT]       = "[D] Choose    [X] Apply    [O] Back",
        [STR_PSET_MAIN_HINT]          = "[D] Navigate    [X] Open / Restart    [O] Back",

        [STR_CH_LIVE]                 = "Live",
        [STR_CH_VIDEOS]               = "Videos",
        [STR_CH_POSTS]                = "Posts",
        [STR_CH_SHORTS]               = "Shorts",
        [STR_CH_MORE_VIDEOS]          = "More videos",
        [STR_CH_LOADING]              = "Loading channel...",
        [STR_CH_VIEW_DESC]            = "View description",
        [STR_CH_CLOSE]                = "[O] Close",
        [STR_CH_FOOTER_HINT]          = "[D] Navigate    [X] Open    [S] Description    [O] Back",

        [STR_OAUTH_TITLE]             = "YouTube Account (Google OAuth 2.0)",
        [STR_OAUTH_ACTIVE]            = "Status: Active session synced with InnerTube",
        [STR_OAUTH_SIGNOUT]           = "[X] Sign out",
        [STR_OAUTH_CONNECTING]        = "Connecting to Google OAuth 2.0...",
        [STR_OAUTH_STEP1]             = "1. On your phone or PC, open a browser and go to:",
        [STR_OAUTH_STEP2]             = "2. Enter the following linking code:",
        [STR_OAUTH_INTRO]             = "Sign in with your Google account using your phone",
        [STR_OAUTH_GENERATE]          = "[X] Generate linking code",
        [STR_OAUTH_FOOTER]            = "[X] Link / Action     [O] Cancel and return home",

        [STR_TAG_ORIGINAL]            = "Original",
        [STR_TAG_DUBBED]              = "Dubbed",
        [STR_TAG_AUTO]                = "Auto",
        [STR_TAG_TRANSLATED]          = "translated",
    },

    /* ======================== PORTUGUES (PT) ======================== */
    [I18N_LANG_PT] = {
        [STR_NAV_HOME]                = "Inicio",
        [STR_NAV_SHORTS]              = "Shorts",
        [STR_NAV_TRENDING]            = "Em alta",
        [STR_NAV_SUBSCRIPTIONS]       = "Inscricoes",
        [STR_NAV_LIBRARY]             = "Biblioteca",
        [STR_NAV_SETTINGS]            = "Configuracoes",
        [STR_SEARCH_PLACEHOLDER]      = "Pesquisar",
        [STR_SEARCH_RESULTS]          = "Resultados da pesquisa",
        [STR_REGION_FMT]              = "Regiao: %s",

        [STR_KEY_SPACE]               = "ESPACO",
        [STR_KEY_DELETE]              = "APAGAR",
        [STR_KEY_SEARCH]              = "BUSCAR",
        [STR_SEARCH_RECOMMENDED]      = "Das pesquisas recomendadas",
        [STR_SEARCH_WATCH_AGAIN]      = "Assistir novamente",
        [STR_SEARCH_NO_HISTORY]       = "Nenhum video assistido recentemente",
        [STR_SEARCH_LOADING_REC]      = "Carregando recomendacoes...",
        [STR_SEARCH_TYPE_HINT]        = "Digite para pesquisar",
        [STR_SEARCH_SEARCHING]        = "Pesquisando...",
        [STR_SEARCH_LOADING_THUMBS]   = "Carregando miniaturas...",
        [STR_SEARCH_CLOSED]           = "Resultados fechados",
        [STR_SEARCH_CANCELLED]        = "Pesquisa cancelada",
        [STR_SEARCH_READY]            = "Resultados prontos",

        [STR_SET_TITLE]               = "Configuracoes",
        [STR_SET_QUALITY]             = "Qualidade de video",
        [STR_SET_AUTOPLAY]            = "Reproducao automatica",
        [STR_SET_LANGUAGE]            = "Idioma",
        [STR_SET_THEME]               = "Tema",
        [STR_SET_THEME_DARK]          = "Escuro",
        [STR_SET_ACCOUNT]             = "Conta Google OAuth 2.0",
        [STR_SET_ACCOUNT_CONNECTED]   = "Conectada (X)",
        [STR_SET_ACCOUNT_SIGNIN]      = "Entrar (X)",
        [STR_SET_SAVED_AUTO]          = "Configuracoes salvas automaticamente",
        [STR_YES]                     = "Sim",
        [STR_NO]                      = "Nao",
        [STR_AUTO]                    = "Auto",
        [STR_STATUS_QUALITY_UPD]      = "Qualidade atualizada",
        [STR_STATUS_AUTOPLAY_ON]      = "Autoplay ativado",
        [STR_STATUS_AUTOPLAY_OFF]     = "Autoplay desativado",
        [STR_STATUS_LANG_UPD]         = "Idioma atualizado",
        [STR_STATUS_DARK_ONLY]        = "Apenas tema escuro disponivel",

        [STR_SUBS_EMPTY_TITLE]        = "Nenhuma inscricao ou sessao iniciada",
        [STR_SUBS_EMPTY_SUB]          = "Inscreva-se ou pressione X para vincular conta",
        [STR_SUBS_LOADING]            = "Carregando inscricoes...",
        [STR_SUBS_NO_VIDEOS_TITLE]    = "Sem videos recentes nas inscricoes",
        [STR_SUBS_NO_VIDEOS_SUB]      = "Inscreva-se em canais ou vincule o Google",
        [STR_HIST_EMPTY_TITLE]        = "O historico esta vazio",
        [STR_HIST_EMPTY_SUB]          = "Os videos assistidos aparecerao aqui",
        [STR_HIST_CLEARED]            = "Historico apagado",
        [STR_SELECT_VIDEO_HINT]       = "Selecione um video com [X]",
        [STR_LOADING_HOME]            = "Carregando Inicio...",
        [STR_LOADING_TRENDING]        = "Carregando Em alta...",
        [STR_LOADING_SHORTS]          = "Carregando Shorts...",
        [STR_LOADING_MORE]            = "Carregando mais videos...",
        [STR_LOADING_WORD]            = "Carregando",
        [STR_NO_VIDEO_AVAILABLE]      = "Nenhum video disponivel",
        [STR_CONSULTING_STREAMS]      = "Consultando streams...",

        [STR_HINT_SETTINGS]           = "[D] Navegar    [X] Alterar    [O] Voltar",
        [STR_HINT_SUBS_LOGIN]         = "[X] Entrar    [D] Navegar    [O] Voltar",
        [STR_HINT_HISTORY]            = "[D] Navegar    [X] Reproduzir    [S] Limpar historico    [O] Voltar",
        [STR_HINT_MAIN]               = "[D] Navegar    [X] Selecionar    [SEL] Pesquisar    [O] Voltar",
        [STR_HINT_SEARCH_SCREEN]      = "[D] Navegar    [X] Selecionar    [S] Apagar    [STA] Buscar    [O] Voltar",

        [STR_PLAYER_DESC]             = "Descricao",
        [STR_PLAYER_SUBSCRIBE]        = "Inscrever-se",
        [STR_PLAYER_SUBSCRIBED]       = "Inscrito",
        [STR_PLAYER_LIVE_BADGE]       = "AO VIVO",
        [STR_PLAYER_LIVE_WORD]        = "Ao vivo",
        [STR_PLAYER_VIEWS]            = "views",
        [STR_PLAYER_VIEWERS]          = "assistindo",
        [STR_PLAYER_VIEWS_LONG]       = "visualizacoes",
        [STR_PLAYER_VIDEO_INFO]       = "Informacoes do video",
        [STR_PLAYER_COMMENTS]         = "Comentarios",
        [STR_PLAYER_COMMENTS_LOADING] = "Carregando comentarios...",
        [STR_PLAYER_COMMENTS_EMPTY]   = "Sem comentarios disponiveis",
        [STR_PLAYER_CLOSE_HINT]       = "[X] ou [O] para fechar",
        [STR_PLAYER_GO_CHANNEL]       = "Ir para o canal",
        [STR_PLAYER_PLAY]             = "Reproduzir",
        [STR_PLAYER_STOPPED]          = "Video parado",
        [STR_PLAYER_LOADING_STREAM]   = "Carregando stream",
        [STR_PLAYER_LOADING_BUFFER]   = "Carregando buffer...",
        [STR_PLAYER_STARTING]         = "Iniciando reproducao...",
        [STR_PLAYER_ERR_VIDEO]        = "Erro ao carregar o video",
        [STR_PLAYER_ERR_LIVE]         = "Erro ao carregar a transmissao",
        [STR_PLAYER_RETRY]            = "Tentar novamente",
        [STR_PLAYER_BACK]             = "Voltar",

        [STR_PSET_QUALITY]            = "Qualidade",
        [STR_PSET_QUALITY_TITLE]      = "Qualidade de video",
        [STR_PSET_LIST_HINT]          = "([X] Lista)",
        [STR_PSET_AUDIO]              = "Faixa de audio",
        [STR_PSET_AUDIO_DEFAULT]      = "Padrao",
        [STR_PSET_AUDIO_ONLY_DEFAULT] = "Apenas audio padrao disponivel",
        [STR_PSET_AUDIO_LANGS_WORD]   = "idiomas",
        [STR_PSET_SUBS]               = "Legendas",
        [STR_PSET_SUBS_OFF]           = "Desativadas",
        [STR_PSET_SUBS_AVAIL_WORD]    = "disponiveis",
        [STR_PSET_SUBS_LOADING]       = "Carregando legendas...",
        [STR_PSET_SUBS_NONE_HINT]     = "Sem legendas disponiveis    [O] Voltar",
        [STR_PSET_SUBS_UNAVAIL]       = "Indisponiveis",
        [STR_PSET_TIME]               = "Tempo de reproducao",
        [STR_PSET_CURRENT]            = "Atual",
        [STR_PSET_SUBMENU_HINT]       = "[D] Escolher    [X] Aplicar    [O] Voltar",
        [STR_PSET_MAIN_HINT]          = "[D] Navegar    [X] Abrir / Reiniciar    [O] Voltar",

        [STR_CH_LIVE]                 = "Ao vivo",
        [STR_CH_VIDEOS]               = "Videos",
        [STR_CH_POSTS]                = "Postagens",
        [STR_CH_SHORTS]               = "Shorts",
        [STR_CH_MORE_VIDEOS]          = "Mais videos",
        [STR_CH_LOADING]              = "Carregando canal...",
        [STR_CH_VIEW_DESC]            = "Ver descricao",
        [STR_CH_CLOSE]                = "[O] Fechar",
        [STR_CH_FOOTER_HINT]          = "[D] Navegar    [X] Abrir    [S] Descricao    [O] Voltar",

        [STR_OAUTH_TITLE]             = "Conta YouTube (Google OAuth 2.0)",
        [STR_OAUTH_ACTIVE]            = "Status: Sessao ativa sincronizada",
        [STR_OAUTH_SIGNOUT]           = "[X] Sair da conta",
        [STR_OAUTH_CONNECTING]        = "Conectando ao Google OAuth 2.0...",
        [STR_OAUTH_STEP1]             = "1. No celular ou PC, abra o navegador e acesse:",
        [STR_OAUTH_STEP2]             = "2. Digite o seguinte codigo de vinculacao:",
        [STR_OAUTH_INTRO]             = "Entre com sua conta Google usando seu celular",
        [STR_OAUTH_GENERATE]          = "[X] Gerar codigo de vinculacao",
        [STR_OAUTH_FOOTER]            = "[X] Vincular / Acao     [O] Cancelar e voltar",

        [STR_TAG_ORIGINAL]            = "Original",
        [STR_TAG_DUBBED]              = "Dublado",
        [STR_TAG_AUTO]                = "Auto",
        [STR_TAG_TRANSLATED]          = "traduzido",
    },

    /* ======================== FRANCAIS (FR) ======================== */
    [I18N_LANG_FR] = {
        [STR_NAV_HOME]                = "Accueil",
        [STR_NAV_SHORTS]              = "Shorts",
        [STR_NAV_TRENDING]            = "Tendances",
        [STR_NAV_SUBSCRIPTIONS]       = "Abonnements",
        [STR_NAV_LIBRARY]             = "Bibliotheque",
        [STR_NAV_SETTINGS]            = "Parametres",
        [STR_SEARCH_PLACEHOLDER]      = "Rechercher",
        [STR_SEARCH_RESULTS]          = "Resultats de recherche",
        [STR_REGION_FMT]              = "Region : %s",

        [STR_KEY_SPACE]               = "ESPACE",
        [STR_KEY_DELETE]              = "EFFACER",
        [STR_KEY_SEARCH]              = "CHERCHER",
        [STR_SEARCH_RECOMMENDED]      = "Recherches recommandees",
        [STR_SEARCH_WATCH_AGAIN]      = "Regarder a nouveau",
        [STR_SEARCH_NO_HISTORY]       = "Aucune video regardee recemment",
        [STR_SEARCH_LOADING_REC]      = "Chargement des recommandations...",
        [STR_SEARCH_TYPE_HINT]        = "Tapez pour rechercher",
        [STR_SEARCH_SEARCHING]        = "Recherche...",
        [STR_SEARCH_LOADING_THUMBS]   = "Chargement des miniatures...",
        [STR_SEARCH_CLOSED]           = "Resultats fermes",
        [STR_SEARCH_CANCELLED]        = "Recherche annulee",
        [STR_SEARCH_READY]            = "Resultats prets",

        [STR_SET_TITLE]               = "Parametres",
        [STR_SET_QUALITY]             = "Qualite video",
        [STR_SET_AUTOPLAY]            = "Lecture automatique",
        [STR_SET_LANGUAGE]            = "Langue",
        [STR_SET_THEME]               = "Theme",
        [STR_SET_THEME_DARK]          = "Sombre",
        [STR_SET_ACCOUNT]             = "Compte Google OAuth 2.0",
        [STR_SET_ACCOUNT_CONNECTED]   = "Connecte (X)",
        [STR_SET_ACCOUNT_SIGNIN]      = "Connexion (X)",
        [STR_SET_SAVED_AUTO]          = "Parametres enregistres automatiquement",
        [STR_YES]                     = "Oui",
        [STR_NO]                      = "Non",
        [STR_AUTO]                    = "Auto",
        [STR_STATUS_QUALITY_UPD]      = "Qualite mise a jour",
        [STR_STATUS_AUTOPLAY_ON]      = "Lecture auto activee",
        [STR_STATUS_AUTOPLAY_OFF]     = "Lecture auto desactivee",
        [STR_STATUS_LANG_UPD]         = "Langue mise a jour",
        [STR_STATUS_DARK_ONLY]        = "Theme sombre uniquement",

        [STR_SUBS_EMPTY_TITLE]        = "Aucun abonnement ni compte connecte",
        [STR_SUBS_EMPTY_SUB]          = "Abonnez-vous ou appuyez sur X pour lier",
        [STR_SUBS_LOADING]            = "Chargement des abonnements...",
        [STR_SUBS_NO_VIDEOS_TITLE]    = "Aucune video recente dans vos abonnements",
        [STR_SUBS_NO_VIDEOS_SUB]      = "Abonnez-vous ou liez votre compte Google",
        [STR_HIST_EMPTY_TITLE]        = "L'historique est vide",
        [STR_HIST_EMPTY_SUB]          = "Les videos regardees apparaitront ici",
        [STR_HIST_CLEARED]            = "Historique efface",
        [STR_SELECT_VIDEO_HINT]       = "Selectionnez une video avec [X]",
        [STR_LOADING_HOME]            = "Chargement Accueil...",
        [STR_LOADING_TRENDING]        = "Chargement Tendances...",
        [STR_LOADING_SHORTS]          = "Chargement Shorts...",
        [STR_LOADING_MORE]            = "Chargement de plus de videos...",
        [STR_LOADING_WORD]            = "Chargement",
        [STR_NO_VIDEO_AVAILABLE]      = "Aucune video disponible",
        [STR_CONSULTING_STREAMS]      = "Recuperation du flux...",

        [STR_HINT_SETTINGS]           = "[D] Naviguer    [X] Modifier    [O] Retour",
        [STR_HINT_SUBS_LOGIN]         = "[X] Connexion    [D] Naviguer    [O] Retour",
        [STR_HINT_HISTORY]            = "[D] Naviguer    [X] Lire    [S] Effacer historique    [O] Retour",
        [STR_HINT_MAIN]               = "[D] Naviguer    [X] Choisir    [SEL] Chercher    [O] Retour",
        [STR_HINT_SEARCH_SCREEN]      = "[D] Naviguer    [X] Choisir    [S] Effacer    [STA] Chercher    [O] Retour",

        [STR_PLAYER_DESC]             = "Description",
        [STR_PLAYER_SUBSCRIBE]        = "S'abonner",
        [STR_PLAYER_SUBSCRIBED]       = "Abonne",
        [STR_PLAYER_LIVE_BADGE]       = "EN DIRECT",
        [STR_PLAYER_LIVE_WORD]        = "En direct",
        [STR_PLAYER_VIEWS]            = "vues",
        [STR_PLAYER_VIEWERS]          = "spectateurs",
        [STR_PLAYER_VIEWS_LONG]       = "vues",
        [STR_PLAYER_VIDEO_INFO]       = "Informations video",
        [STR_PLAYER_COMMENTS]         = "Commentaires",
        [STR_PLAYER_COMMENTS_LOADING] = "Chargement des commentaires...",
        [STR_PLAYER_COMMENTS_EMPTY]   = "Aucun commentaire disponible",
        [STR_PLAYER_CLOSE_HINT]       = "[X] ou [O] pour fermer",
        [STR_PLAYER_GO_CHANNEL]       = "Voir la chaine",
        [STR_PLAYER_PLAY]             = "Lire",
        [STR_PLAYER_STOPPED]          = "Video arretee",
        [STR_PLAYER_LOADING_STREAM]   = "Chargement du flux",
        [STR_PLAYER_LOADING_BUFFER]   = "Mise en memoire...",
        [STR_PLAYER_STARTING]         = "Demarrage...",
        [STR_PLAYER_ERR_VIDEO]        = "Erreur de chargement video",
        [STR_PLAYER_ERR_LIVE]         = "Erreur de chargement direct",
        [STR_PLAYER_RETRY]            = "Reessayer",
        [STR_PLAYER_BACK]             = "Retour",

        [STR_PSET_QUALITY]            = "Qualite",
        [STR_PSET_QUALITY_TITLE]      = "Qualite video",
        [STR_PSET_LIST_HINT]          = "([X] Liste)",
        [STR_PSET_AUDIO]              = "Piste audio",
        [STR_PSET_AUDIO_DEFAULT]      = "Par defaut",
        [STR_PSET_AUDIO_ONLY_DEFAULT] = "Audio par defaut uniquement",
        [STR_PSET_AUDIO_LANGS_WORD]   = "langues",
        [STR_PSET_SUBS]               = "Sous-titres",
        [STR_PSET_SUBS_OFF]           = "Desactives",
        [STR_PSET_SUBS_AVAIL_WORD]    = "disponibles",
        [STR_PSET_SUBS_LOADING]       = "Chargement des sous-titres...",
        [STR_PSET_SUBS_NONE_HINT]     = "Aucun sous-titre disponible    [O] Retour",
        [STR_PSET_SUBS_UNAVAIL]       = "Indisponibles",
        [STR_PSET_TIME]               = "Temps de lecture",
        [STR_PSET_CURRENT]            = "Actif",
        [STR_PSET_SUBMENU_HINT]       = "[D] Choisir    [X] Appliquer    [O] Retour",
        [STR_PSET_MAIN_HINT]          = "[D] Naviguer    [X] Ouvrir / 0:00    [O] Retour",

        [STR_CH_LIVE]                 = "En direct",
        [STR_CH_VIDEOS]               = "Videos",
        [STR_CH_POSTS]                = "Posts",
        [STR_CH_SHORTS]               = "Shorts",
        [STR_CH_MORE_VIDEOS]          = "Plus de videos",
        [STR_CH_LOADING]              = "Chargement de la chaine...",
        [STR_CH_VIEW_DESC]            = "Voir description",
        [STR_CH_CLOSE]                = "[O] Fermer",
        [STR_CH_FOOTER_HINT]          = "[D] Naviguer    [X] Ouvrir    [S] Description    [O] Retour",

        [STR_OAUTH_TITLE]             = "Compte YouTube (Google OAuth 2.0)",
        [STR_OAUTH_ACTIVE]            = "Statut : Session active synchronisee",
        [STR_OAUTH_SIGNOUT]           = "[X] Deconnexion",
        [STR_OAUTH_CONNECTING]        = "Connexion a Google OAuth 2.0...",
        [STR_OAUTH_STEP1]             = "1. Sur telephone ou PC, ouvrez le navigateur sur :",
        [STR_OAUTH_STEP2]             = "2. Saisissez le code d'association suivant :",
        [STR_OAUTH_INTRO]             = "Connectez-vous avec Google via votre telephone",
        [STR_OAUTH_GENERATE]          = "[X] Generer le code",
        [STR_OAUTH_FOOTER]            = "[X] Lier / Action     [O] Annuler et retour",

        [STR_TAG_ORIGINAL]            = "Original",
        [STR_TAG_DUBBED]              = "Double",
        [STR_TAG_AUTO]                = "Auto",
        [STR_TAG_TRANSLATED]          = "traduit",
    },

    /* ======================== DEUTSCH (DE) ======================== */
    [I18N_LANG_DE] = {
        [STR_NAV_HOME]                = "Startseite",
        [STR_NAV_SHORTS]              = "Shorts",
        [STR_NAV_TRENDING]            = "Trends",
        [STR_NAV_SUBSCRIPTIONS]       = "Abos",
        [STR_NAV_LIBRARY]             = "Mediathek",
        [STR_NAV_SETTINGS]            = "Einstellungen",
        [STR_SEARCH_PLACEHOLDER]      = "Suchen",
        [STR_SEARCH_RESULTS]          = "Suchergebnisse",
        [STR_REGION_FMT]              = "Region: %s",

        [STR_KEY_SPACE]               = "LEER",
        [STR_KEY_DELETE]              = "LOSCHEN",
        [STR_KEY_SEARCH]              = "SUCHEN",
        [STR_SEARCH_RECOMMENDED]      = "Aus empfohlenen Suchen",
        [STR_SEARCH_WATCH_AGAIN]      = "Nochmals ansehen",
        [STR_SEARCH_NO_HISTORY]       = "Noch keine angesehenen Videos",
        [STR_SEARCH_LOADING_REC]      = "Empfehlungen werden geladen...",
        [STR_SEARCH_TYPE_HINT]        = "Zum Suchen tippen",
        [STR_SEARCH_SEARCHING]        = "Suche lauft...",
        [STR_SEARCH_LOADING_THUMBS]   = "Vorschaubilder laden...",
        [STR_SEARCH_CLOSED]           = "Ergebnisse geschlossen",
        [STR_SEARCH_CANCELLED]        = "Suche abgebrochen",
        [STR_SEARCH_READY]            = "Ergebnisse bereit",

        [STR_SET_TITLE]               = "Einstellungen",
        [STR_SET_QUALITY]             = "Videoqualitat",
        [STR_SET_AUTOPLAY]            = "Autoplay",
        [STR_SET_LANGUAGE]            = "Sprache",
        [STR_SET_THEME]               = "Design",
        [STR_SET_THEME_DARK]          = "Dunkel",
        [STR_SET_ACCOUNT]             = "Google OAuth 2.0 Konto",
        [STR_SET_ACCOUNT_CONNECTED]   = "Verbunden (X)",
        [STR_SET_ACCOUNT_SIGNIN]      = "Anmelden (X)",
        [STR_SET_SAVED_AUTO]          = "Einstellungen werden automatisch gespeichert",
        [STR_YES]                     = "Ja",
        [STR_NO]                      = "Nein",
        [STR_AUTO]                    = "Auto",
        [STR_STATUS_QUALITY_UPD]      = "Qualitat aktualisiert",
        [STR_STATUS_AUTOPLAY_ON]      = "Autoplay aktiviert",
        [STR_STATUS_AUTOPLAY_OFF]     = "Autoplay deaktiviert",
        [STR_STATUS_LANG_UPD]         = "Sprache aktualisiert",
        [STR_STATUS_DARK_ONLY]        = "Nur dunkles Design verfugbar",

        [STR_SUBS_EMPTY_TITLE]        = "Keine Abos oder aktive Anmeldung",
        [STR_SUBS_EMPTY_SUB]          = "Abonniere Kanale oder drucke X zum Anmelden",
        [STR_SUBS_LOADING]            = "Abos werden geladen...",
        [STR_SUBS_NO_VIDEOS_TITLE]    = "Keine neuen Videos in deinen Abos",
        [STR_SUBS_NO_VIDEOS_SUB]      = "Abonniere Kanale oder verbinde Google",
        [STR_HIST_EMPTY_TITLE]        = "Der Verlauf ist leer",
        [STR_HIST_EMPTY_SUB]          = "Angesehene Videos erscheinen hier",
        [STR_HIST_CLEARED]            = "Verlauf geloscht",
        [STR_SELECT_VIDEO_HINT]       = "Video mit [X] auswahlen",
        [STR_LOADING_HOME]            = "Startseite laden...",
        [STR_LOADING_TRENDING]        = "Trends laden...",
        [STR_LOADING_SHORTS]          = "Shorts laden...",
        [STR_LOADING_MORE]            = "Weitere Videos laden...",
        [STR_LOADING_WORD]            = "Laden",
        [STR_NO_VIDEO_AVAILABLE]      = "Kein Video verfugbar",
        [STR_CONSULTING_STREAMS]      = "Stream wird abgerufen...",

        [STR_HINT_SETTINGS]           = "[D] Navigieren    [X] Andern    [O] Zuruck",
        [STR_HINT_SUBS_LOGIN]         = "[X] Anmelden    [D] Navigieren    [O] Zuruck",
        [STR_HINT_HISTORY]            = "[D] Navigieren    [X] Abspielen    [S] Verlauf loschen    [O] Zuruck",
        [STR_HINT_MAIN]               = "[D] Navigieren    [X] Auswahlen    [SEL] Suchen    [O] Zuruck",
        [STR_HINT_SEARCH_SCREEN]      = "[D] Navigieren    [X] Auswahlen    [S] Loschen    [STA] Suchen    [O] Zuruck",

        [STR_PLAYER_DESC]             = "Beschreibung",
        [STR_PLAYER_SUBSCRIBE]        = "Abonnieren",
        [STR_PLAYER_SUBSCRIBED]       = "Abonniert",
        [STR_PLAYER_LIVE_BADGE]       = "LIVE",
        [STR_PLAYER_LIVE_WORD]        = "Live",
        [STR_PLAYER_VIEWS]            = "Aufrufe",
        [STR_PLAYER_VIEWERS]          = "Zuschauer",
        [STR_PLAYER_VIEWS_LONG]       = "Aufrufe",
        [STR_PLAYER_VIDEO_INFO]       = "Videoinformationen",
        [STR_PLAYER_COMMENTS]         = "Kommentare",
        [STR_PLAYER_COMMENTS_LOADING] = "Kommentare werden geladen...",
        [STR_PLAYER_COMMENTS_EMPTY]   = "Keine Kommentare verfugbar",
        [STR_PLAYER_CLOSE_HINT]       = "[X] oder [O] zum Schliessen",
        [STR_PLAYER_GO_CHANNEL]       = "Zum Kanal",
        [STR_PLAYER_PLAY]             = "Abspielen",
        [STR_PLAYER_STOPPED]          = "Video gestoppt",
        [STR_PLAYER_LOADING_STREAM]   = "Stream wird geladen",
        [STR_PLAYER_LOADING_BUFFER]   = "Puffern...",
        [STR_PLAYER_STARTING]         = "Wiedergabe startet...",
        [STR_PLAYER_ERR_VIDEO]        = "Fehler beim Laden des Videos",
        [STR_PLAYER_ERR_LIVE]         = "Fehler beim Laden des Livestreams",
        [STR_PLAYER_RETRY]            = "Erneut versuchen",
        [STR_PLAYER_BACK]             = "Zuruck",

        [STR_PSET_QUALITY]            = "Qualitat",
        [STR_PSET_QUALITY_TITLE]      = "Videoqualitat",
        [STR_PSET_LIST_HINT]          = "([X] Liste)",
        [STR_PSET_AUDIO]              = "Audiospur",
        [STR_PSET_AUDIO_DEFAULT]      = "Standard",
        [STR_PSET_AUDIO_ONLY_DEFAULT] = "Nur Standard-Audio verfugbar",
        [STR_PSET_AUDIO_LANGS_WORD]   = "Sprachen",
        [STR_PSET_SUBS]               = "Untertitel",
        [STR_PSET_SUBS_OFF]           = "Aus",
        [STR_PSET_SUBS_AVAIL_WORD]    = "verfugbar",
        [STR_PSET_SUBS_LOADING]       = "Untertitel laden...",
        [STR_PSET_SUBS_NONE_HINT]     = "Keine Untertitel verfugbar    [O] Zuruck",
        [STR_PSET_SUBS_UNAVAIL]       = "Nicht verfugbar",
        [STR_PSET_TIME]               = "Wiedergabezeit",
        [STR_PSET_CURRENT]            = "Aktiv",
        [STR_PSET_SUBMENU_HINT]       = "[D] Wahlen    [X] Anwenden    [O] Zuruck",
        [STR_PSET_MAIN_HINT]          = "[D] Navigieren    [X] Offnen / 0:00    [O] Zuruck",

        [STR_CH_LIVE]                 = "Live",
        [STR_CH_VIDEOS]               = "Videos",
        [STR_CH_POSTS]                = "Beitrage",
        [STR_CH_SHORTS]               = "Shorts",
        [STR_CH_MORE_VIDEOS]          = "Mehr Videos",
        [STR_CH_LOADING]              = "Kanal wird geladen...",
        [STR_CH_VIEW_DESC]            = "Beschreibung",
        [STR_CH_CLOSE]                = "[O] Schliessen",
        [STR_CH_FOOTER_HINT]          = "[D] Navigieren    [X] Offnen    [S] Beschreibung    [O] Zuruck",

        [STR_OAUTH_TITLE]             = "YouTube-Konto (Google OAuth 2.0)",
        [STR_OAUTH_ACTIVE]            = "Status: Aktive Sitzung synchronisiert",
        [STR_OAUTH_SIGNOUT]           = "[X] Abmelden",
        [STR_OAUTH_CONNECTING]        = "Verbindung zu Google OAuth 2.0...",
        [STR_OAUTH_STEP1]             = "1. Offne am Handy oder PC den Browser und gehe zu:",
        [STR_OAUTH_STEP2]             = "2. Gib folgenden Verbindungscode ein:",
        [STR_OAUTH_INTRO]             = "Melde dich mit deinem Google-Konto per Handy an",
        [STR_OAUTH_GENERATE]          = "[X] Code generieren",
        [STR_OAUTH_FOOTER]            = "[X] Verbinden / Aktion     [O] Abbrechen",

        [STR_TAG_ORIGINAL]            = "Original",
        [STR_TAG_DUBBED]              = "Synchron",
        [STR_TAG_AUTO]                = "Auto",
        [STR_TAG_TRANSLATED]          = "ubersetzt",
    },

    /* ======================== ITALIANO (IT) ======================== */
    [I18N_LANG_IT] = {
        [STR_NAV_HOME]                = "Home",
        [STR_NAV_SHORTS]              = "Shorts",
        [STR_NAV_TRENDING]            = "Tendenze",
        [STR_NAV_SUBSCRIPTIONS]       = "Iscrizioni",
        [STR_NAV_LIBRARY]             = "Raccolta",
        [STR_NAV_SETTINGS]            = "Impostazioni",
        [STR_SEARCH_PLACEHOLDER]      = "Cerca",
        [STR_SEARCH_RESULTS]          = "Risultati di ricerca",
        [STR_REGION_FMT]              = "Regione: %s",

        [STR_KEY_SPACE]               = "SPAZIO",
        [STR_KEY_DELETE]              = "CANC",
        [STR_KEY_SEARCH]              = "CERCA",
        [STR_SEARCH_RECOMMENDED]      = "Dalle ricerche consigliate",
        [STR_SEARCH_WATCH_AGAIN]      = "Guarda di nuovo",
        [STR_SEARCH_NO_HISTORY]       = "Nessun video guardato di recente",
        [STR_SEARCH_LOADING_REC]      = "Caricamento consigliati...",
        [STR_SEARCH_TYPE_HINT]        = "Scrivi per cercare",
        [STR_SEARCH_SEARCHING]        = "Ricerca in corso...",
        [STR_SEARCH_LOADING_THUMBS]   = "Caricamento miniature...",
        [STR_SEARCH_CLOSED]           = "Risultati chiusi",
        [STR_SEARCH_CANCELLED]        = "Ricerca annullata",
        [STR_SEARCH_READY]            = "Risultati pronti",

        [STR_SET_TITLE]               = "Impostazioni",
        [STR_SET_QUALITY]             = "Qualita video",
        [STR_SET_AUTOPLAY]            = "Riproduzione automatica",
        [STR_SET_LANGUAGE]            = "Lingua",
        [STR_SET_THEME]               = "Tema",
        [STR_SET_THEME_DARK]          = "Scuro",
        [STR_SET_ACCOUNT]             = "Account Google OAuth 2.0",
        [STR_SET_ACCOUNT_CONNECTED]   = "Connesso (X)",
        [STR_SET_ACCOUNT_SIGNIN]      = "Accedi (X)",
        [STR_SET_SAVED_AUTO]          = "Impostazioni salvate automaticamente",
        [STR_YES]                     = "Si",
        [STR_NO]                      = "No",
        [STR_AUTO]                    = "Auto",
        [STR_STATUS_QUALITY_UPD]      = "Qualita aggiornata",
        [STR_STATUS_AUTOPLAY_ON]      = "Autoplay attivo",
        [STR_STATUS_AUTOPLAY_OFF]     = "Autoplay disattivato",
        [STR_STATUS_LANG_UPD]         = "Lingua aggiornata",
        [STR_STATUS_DARK_ONLY]        = "Solo tema scuro disponibile",

        [STR_SUBS_EMPTY_TITLE]        = "Nessuna iscrizione o sessione attiva",
        [STR_SUBS_EMPTY_SUB]          = "Iscriviti o premi X per collegare l'account",
        [STR_SUBS_LOADING]            = "Caricamento iscrizioni...",
        [STR_SUBS_NO_VIDEOS_TITLE]    = "Nessun video recente nelle iscrizioni",
        [STR_SUBS_NO_VIDEOS_SUB]      = "Iscriviti ai canali o collega Google",
        [STR_HIST_EMPTY_TITLE]        = "La cronologia e vuota",
        [STR_HIST_EMPTY_SUB]          = "I video che guardi appariranno qui",
        [STR_HIST_CLEARED]            = "Cronologia cancellata",
        [STR_SELECT_VIDEO_HINT]       = "Seleziona un video con [X]",
        [STR_LOADING_HOME]            = "Caricamento Home...",
        [STR_LOADING_TRENDING]        = "Caricamento Tendenze...",
        [STR_LOADING_SHORTS]          = "Caricamento Shorts...",
        [STR_LOADING_MORE]            = "Caricamento altri video...",
        [STR_LOADING_WORD]            = "Caricamento",
        [STR_NO_VIDEO_AVAILABLE]      = "Nessun video disponibile",
        [STR_CONSULTING_STREAMS]      = "Recupero stream...",

        [STR_HINT_SETTINGS]           = "[D] Naviga    [X] Cambia    [O] Indietro",
        [STR_HINT_SUBS_LOGIN]         = "[X] Accedi    [D] Naviga    [O] Indietro",
        [STR_HINT_HISTORY]            = "[D] Naviga    [X] Riproduci    [S] Cancella cronologia    [O] Indietro",
        [STR_HINT_MAIN]               = "[D] Naviga    [X] Seleziona    [SEL] Cerca    [O] Indietro",
        [STR_HINT_SEARCH_SCREEN]      = "[D] Naviga    [X] Seleziona    [S] Canc    [STA] Cerca    [O] Indietro",

        [STR_PLAYER_DESC]             = "Descrizione",
        [STR_PLAYER_SUBSCRIBE]        = "Iscriviti",
        [STR_PLAYER_SUBSCRIBED]       = "Iscritto",
        [STR_PLAYER_LIVE_BADGE]       = "DAL VIVO",
        [STR_PLAYER_LIVE_WORD]        = "Dal vivo",
        [STR_PLAYER_VIEWS]            = "visual.",
        [STR_PLAYER_VIEWERS]          = "spettatori",
        [STR_PLAYER_VIEWS_LONG]       = "visualizzazioni",
        [STR_PLAYER_VIDEO_INFO]       = "Informazioni video",
        [STR_PLAYER_COMMENTS]         = "Commenti",
        [STR_PLAYER_COMMENTS_LOADING] = "Caricamento commenti...",
        [STR_PLAYER_COMMENTS_EMPTY]   = "Nessun commento disponibile",
        [STR_PLAYER_CLOSE_HINT]       = "[X] o [O] per chiudere",
        [STR_PLAYER_GO_CHANNEL]       = "Vai al canale",
        [STR_PLAYER_PLAY]             = "Riproduci",
        [STR_PLAYER_STOPPED]          = "Video interrotto",
        [STR_PLAYER_LOADING_STREAM]   = "Caricamento stream",
        [STR_PLAYER_LOADING_BUFFER]   = "Buffering...",
        [STR_PLAYER_STARTING]         = "Avvio riproduzione...",
        [STR_PLAYER_ERR_VIDEO]        = "Errore caricamento video",
        [STR_PLAYER_ERR_LIVE]         = "Errore caricamento diretta",
        [STR_PLAYER_RETRY]            = "Riprova",
        [STR_PLAYER_BACK]             = "Indietro",

        [STR_PSET_QUALITY]            = "Qualita",
        [STR_PSET_QUALITY_TITLE]      = "Qualita video",
        [STR_PSET_LIST_HINT]          = "([X] Lista)",
        [STR_PSET_AUDIO]              = "Traccia audio",
        [STR_PSET_AUDIO_DEFAULT]      = "Predefinita",
        [STR_PSET_AUDIO_ONLY_DEFAULT] = "Solo audio predefinito disponibile",
        [STR_PSET_AUDIO_LANGS_WORD]   = "lingue",
        [STR_PSET_SUBS]               = "Sottotitoli",
        [STR_PSET_SUBS_OFF]           = "Disattivati",
        [STR_PSET_SUBS_AVAIL_WORD]    = "disponibili",
        [STR_PSET_SUBS_LOADING]       = "Caricamento sottotitoli...",
        [STR_PSET_SUBS_NONE_HINT]     = "Nessun sottotitolo disponibile    [O] Indietro",
        [STR_PSET_SUBS_UNAVAIL]       = "Non disponibili",
        [STR_PSET_TIME]               = "Tempo di riproduzione",
        [STR_PSET_CURRENT]            = "Attivo",
        [STR_PSET_SUBMENU_HINT]       = "[D] Scegli    [X] Applica    [O] Indietro",
        [STR_PSET_MAIN_HINT]          = "[D] Naviga    [X] Apri / 0:00    [O] Indietro",

        [STR_CH_LIVE]                 = "Dal vivo",
        [STR_CH_VIDEOS]               = "Video",
        [STR_CH_POSTS]                = "Post",
        [STR_CH_SHORTS]               = "Shorts",
        [STR_CH_MORE_VIDEOS]          = "Altri video",
        [STR_CH_LOADING]              = "Caricamento canale...",
        [STR_CH_VIEW_DESC]            = "Descrizione",
        [STR_CH_CLOSE]                = "[O] Chiudi",
        [STR_CH_FOOTER_HINT]          = "[D] Naviga    [X] Apri    [S] Descrizione    [O] Indietro",

        [STR_OAUTH_TITLE]             = "Account YouTube (Google OAuth 2.0)",
        [STR_OAUTH_ACTIVE]            = "Stato: Sessione attiva sincronizzata",
        [STR_OAUTH_SIGNOUT]           = "[X] Disconnetti",
        [STR_OAUTH_CONNECTING]        = "Connessione a Google OAuth 2.0...",
        [STR_OAUTH_STEP1]             = "1. Su telefono o PC, apri il browser e vai su:",
        [STR_OAUTH_STEP2]             = "2. Inserisci il seguente codice:",
        [STR_OAUTH_INTRO]             = "Accedi con il tuo account Google dal telefono",
        [STR_OAUTH_GENERATE]          = "[X] Genera codice",
        [STR_OAUTH_FOOTER]            = "[X] Collega / Azione     [O] Annulla e torna",

        [STR_TAG_ORIGINAL]            = "Originale",
        [STR_TAG_DUBBED]              = "Doppiato",
        [STR_TAG_AUTO]                = "Auto",
        [STR_TAG_TRANSLATED]          = "tradotto",
    },

    /* ======================== RUSSIAN (RU) ======================== */
    [I18N_LANG_RU] = {
        [STR_NAV_HOME]                = "Главная",
        [STR_NAV_SHORTS]              = "Shorts",
        [STR_NAV_TRENDING]            = "В тренде",
        [STR_NAV_SUBSCRIPTIONS]       = "Подписки",
        [STR_NAV_LIBRARY]             = "Библиотека",
        [STR_NAV_SETTINGS]            = "Настройки",
        [STR_SEARCH_PLACEHOLDER]      = "Поиск",
        [STR_SEARCH_RESULTS]          = "Результаты поиска",
        [STR_REGION_FMT]              = "Регион: %s",

        [STR_KEY_SPACE]               = "ПРОБЕЛ",
        [STR_KEY_DELETE]              = "УДАЛИТЬ",
        [STR_KEY_SEARCH]              = "ПОИСК",
        [STR_SEARCH_RECOMMENDED]      = "Рекомендуемые запросы",
        [STR_SEARCH_WATCH_AGAIN]      = "Посмотреть снова",
        [STR_SEARCH_NO_HISTORY]       = "Недавно просмотренных видео пока нет",
        [STR_SEARCH_LOADING_REC]      = "Загрузка рекомендаций...",
        [STR_SEARCH_TYPE_HINT]        = "Введите запрос",
        [STR_SEARCH_SEARCHING]        = "Поиск...",
        [STR_SEARCH_LOADING_THUMBS]   = "Загрузка превью...",
        [STR_SEARCH_CLOSED]           = "Результаты закрыты",
        [STR_SEARCH_CANCELLED]        = "Поиск отменен",
        [STR_SEARCH_READY]            = "Результаты готовы",

        [STR_SET_TITLE]               = "Настройки",
        [STR_SET_QUALITY]             = "Качество видео",
        [STR_SET_AUTOPLAY]            = "Автовоспроизведение",
        [STR_SET_LANGUAGE]            = "Язык",
        [STR_SET_THEME]               = "Тема",
        [STR_SET_THEME_DARK]          = "Темная",
        [STR_SET_ACCOUNT]             = "Аккаунт Google OAuth 2.0",
        [STR_SET_ACCOUNT_CONNECTED]   = "Подключен (X)",
        [STR_SET_ACCOUNT_SIGNIN]      = "Войти (X)",
        [STR_SET_SAVED_AUTO]          = "Настройки сохраняются автоматически",
        [STR_YES]                     = "Да",
        [STR_NO]                      = "Нет",
        [STR_AUTO]                    = "Авто",
        [STR_STATUS_QUALITY_UPD]      = "Качество обновлено",
        [STR_STATUS_AUTOPLAY_ON]      = "Автовоспроизведение вкл.",
        [STR_STATUS_AUTOPLAY_OFF]     = "Автовоспроизведение выкл.",
        [STR_STATUS_LANG_UPD]         = "Язык обновлен",
        [STR_STATUS_DARK_ONLY]        = "Доступна только темная тема",

        [STR_SUBS_EMPTY_TITLE]        = "Нет подписок или активного входа",
        [STR_SUBS_EMPTY_SUB]          = "Подпишитесь или нажмите X для входа",
        [STR_SUBS_LOADING]            = "Загрузка подписок...",
        [STR_SUBS_NO_VIDEOS_TITLE]    = "Нет новых видео в подписках",
        [STR_SUBS_NO_VIDEOS_SUB]      = "Подпишитесь на каналы или войдите в Google",
        [STR_HIST_EMPTY_TITLE]        = "История просмотров пуста",
        [STR_HIST_EMPTY_SUB]          = "Просмотренные видео появятся здесь",
        [STR_HIST_CLEARED]            = "История очищена",
        [STR_SELECT_VIDEO_HINT]       = "Выберите видео кнопкой [X]",
        [STR_LOADING_HOME]            = "Загрузка главной...",
        [STR_LOADING_TRENDING]        = "Загрузка трендов...",
        [STR_LOADING_SHORTS]          = "Загрузка Shorts...",
        [STR_LOADING_MORE]            = "Загрузка видео...",
        [STR_LOADING_WORD]            = "Загрузка",
        [STR_NO_VIDEO_AVAILABLE]      = "Видео недоступно",
        [STR_CONSULTING_STREAMS]      = "Получение потока...",

        [STR_HINT_SETTINGS]           = "[D] Выбор    [X] Изменить    [O] Назад",
        [STR_HINT_SUBS_LOGIN]         = "[X] Войти    [D] Выбор    [O] Назад",
        [STR_HINT_HISTORY]            = "[D] Выбор    [X] Играть    [S] Очистить    [O] Назад",
        [STR_HINT_MAIN]               = "[D] Выбор    [X] Открыть    [SEL] Поиск    [O] Назад",
        [STR_HINT_SEARCH_SCREEN]      = "[D] Выбор    [X] Ввод    [S] Удалить    [STA] Поиск    [O] Назад",

        [STR_PLAYER_DESC]             = "Описание",
        [STR_PLAYER_SUBSCRIBE]        = "Подписаться",
        [STR_PLAYER_SUBSCRIBED]       = "Вы подписаны",
        [STR_PLAYER_LIVE_BADGE]       = "ЭФИР",
        [STR_PLAYER_LIVE_WORD]        = "В эфире",
        [STR_PLAYER_VIEWS]            = "просм.",
        [STR_PLAYER_VIEWERS]          = "зрителей",
        [STR_PLAYER_VIEWS_LONG]       = "просмотров",
        [STR_PLAYER_VIDEO_INFO]       = "О видео",
        [STR_PLAYER_COMMENTS]         = "Комментарии",
        [STR_PLAYER_COMMENTS_LOADING] = "Загрузка комментариев...",
        [STR_PLAYER_COMMENTS_EMPTY]   = "Комментариев нет",
        [STR_PLAYER_CLOSE_HINT]       = "[X] или [O] чтобы закрыть",
        [STR_PLAYER_GO_CHANNEL]       = "Перейти на канал",
        [STR_PLAYER_PLAY]             = "Смотреть",
        [STR_PLAYER_STOPPED]          = "Видео остановлено",
        [STR_PLAYER_LOADING_STREAM]   = "Загрузка потока",
        [STR_PLAYER_LOADING_BUFFER]   = "Буферизация...",
        [STR_PLAYER_STARTING]         = "Запуск видео...",
        [STR_PLAYER_ERR_VIDEO]        = "Ошибка загрузки видео",
        [STR_PLAYER_ERR_LIVE]         = "Ошибка загрузки эфира",
        [STR_PLAYER_RETRY]            = "Повторить",
        [STR_PLAYER_BACK]             = "Назад",

        [STR_PSET_QUALITY]            = "Качество",
        [STR_PSET_QUALITY_TITLE]      = "Качество видео",
        [STR_PSET_LIST_HINT]          = "([X] Список)",
        [STR_PSET_AUDIO]              = "Аудиодорожка",
        [STR_PSET_AUDIO_DEFAULT]      = "По умолчанию",
        [STR_PSET_AUDIO_ONLY_DEFAULT] = "Только стандартный звук",
        [STR_PSET_AUDIO_LANGS_WORD]   = "яз.",
        [STR_PSET_SUBS]               = "Субтитры",
        [STR_PSET_SUBS_OFF]           = "Выкл.",
        [STR_PSET_SUBS_AVAIL_WORD]    = "доступно",
        [STR_PSET_SUBS_LOADING]       = "Загрузка субтитров...",
        [STR_PSET_SUBS_NONE_HINT]     = "Субтитры недоступны    [O] Назад",
        [STR_PSET_SUBS_UNAVAIL]       = "Недоступно",
        [STR_PSET_TIME]               = "Время воспроизведения",
        [STR_PSET_CURRENT]            = "Текущ.",
        [STR_PSET_SUBMENU_HINT]       = "[D] Выбор    [X] Применить    [O] Назад",
        [STR_PSET_MAIN_HINT]          = "[D] Выбор    [X] Открыть / 0:00    [O] Назад",

        [STR_CH_LIVE]                 = "В эфире",
        [STR_CH_VIDEOS]               = "Видео",
        [STR_CH_POSTS]                = "Записи",
        [STR_CH_SHORTS]               = "Shorts",
        [STR_CH_MORE_VIDEOS]          = "Еще видео",
        [STR_CH_LOADING]              = "Загрузка канала...",
        [STR_CH_VIEW_DESC]            = "Описание",
        [STR_CH_CLOSE]                = "[O] Закрыть",
        [STR_CH_FOOTER_HINT]          = "[D] Выбор    [X] Открыть    [S] Описание    [O] Назад",

        [STR_OAUTH_TITLE]             = "Аккаунт YouTube (Google OAuth 2.0)",
        [STR_OAUTH_ACTIVE]            = "Статус: Активная сессия синхронизирована",
        [STR_OAUTH_SIGNOUT]           = "[X] Выйти",
        [STR_OAUTH_CONNECTING]        = "Подключение к Google OAuth 2.0...",
        [STR_OAUTH_STEP1]             = "1. Откройте браузер на телефоне или ПК:",
        [STR_OAUTH_STEP2]             = "2. Введите следующий код:",
        [STR_OAUTH_INTRO]             = "Войдите в аккаунт Google с телефона",
        [STR_OAUTH_GENERATE]          = "[X] Получить код",
        [STR_OAUTH_FOOTER]            = "[X] Войти / Действие     [O] Отмена",

        [STR_TAG_ORIGINAL]            = "Оригинал",
        [STR_TAG_DUBBED]              = "Дубляж",
        [STR_TAG_AUTO]                = "Авто",
        [STR_TAG_TRANSLATED]          = "перевод",
    },

    /* ======================== JAPANESE (JA) ======================== */
    [I18N_LANG_JA] = {
        [STR_NAV_HOME]                = "ホーム",
        [STR_NAV_SHORTS]              = "ショート",
        [STR_NAV_TRENDING]            = "急上昇",
        [STR_NAV_SUBSCRIPTIONS]       = "登録チャンネル",
        [STR_NAV_LIBRARY]             = "ライブラリ",
        [STR_NAV_SETTINGS]            = "設定",
        [STR_SEARCH_PLACEHOLDER]      = "検索",
        [STR_SEARCH_RESULTS]          = "検索結果",
        [STR_REGION_FMT]              = "地域: %s",

        [STR_KEY_SPACE]               = "空白",
        [STR_KEY_DELETE]              = "削除",
        [STR_KEY_SEARCH]              = "検索",
        [STR_SEARCH_RECOMMENDED]      = "おすすめの検索",
        [STR_SEARCH_WATCH_AGAIN]      = "もう一度見る",
        [STR_SEARCH_NO_HISTORY]       = "最近視聴した動画はありません",
        [STR_SEARCH_LOADING_REC]      = "おすすめを読み込み中...",
        [STR_SEARCH_TYPE_HINT]        = "キーワードを入力",
        [STR_SEARCH_SEARCHING]        = "検索中...",
        [STR_SEARCH_LOADING_THUMBS]   = "サムネイル読み込み中...",
        [STR_SEARCH_CLOSED]           = "検索結果を閉じました",
        [STR_SEARCH_CANCELLED]        = "検索をキャンセルしました",
        [STR_SEARCH_READY]            = "検索完了",

        [STR_SET_TITLE]               = "設定",
        [STR_SET_QUALITY]             = "画質",
        [STR_SET_AUTOPLAY]            = "自動再生",
        [STR_SET_LANGUAGE]            = "言語",
        [STR_SET_THEME]               = "テーマ",
        [STR_SET_THEME_DARK]          = "ダーク",
        [STR_SET_ACCOUNT]             = "Google OAuth 2.0 アカウント",
        [STR_SET_ACCOUNT_CONNECTED]   = "接続済み (X)",
        [STR_SET_ACCOUNT_SIGNIN]      = "ログイン (X)",
        [STR_SET_SAVED_AUTO]          = "設定は自動で保存されます",
        [STR_YES]                     = "オン",
        [STR_NO]                      = "オフ",
        [STR_AUTO]                    = "自動",
        [STR_STATUS_QUALITY_UPD]      = "画質を更新しました",
        [STR_STATUS_AUTOPLAY_ON]      = "自動再生オン",
        [STR_STATUS_AUTOPLAY_OFF]     = "自動再生オフ",
        [STR_STATUS_LANG_UPD]         = "言語を更新しました",
        [STR_STATUS_DARK_ONLY]        = "ダークテーマのみ対応",

        [STR_SUBS_EMPTY_TITLE]        = "登録チャンネルまたはログインがありません",
        [STR_SUBS_EMPTY_SUB]          = "登録するかXボタンでアカウント連携してください",
        [STR_SUBS_LOADING]            = "登録チャンネルを読み込み中...",
        [STR_SUBS_NO_VIDEOS_TITLE]    = "登録チャンネルに最近の動画がありません",
        [STR_SUBS_NO_VIDEOS_SUB]      = "チャンネル登録かGoogle連携を行ってください",
        [STR_HIST_EMPTY_TITLE]        = "再生履歴は空です",
        [STR_HIST_EMPTY_SUB]          = "視聴した動画がここに表示されます",
        [STR_HIST_CLEARED]            = "履歴を削除しました",
        [STR_SELECT_VIDEO_HINT]       = "[X] で動画を選択",
        [STR_LOADING_HOME]            = "ホームを読み込み中...",
        [STR_LOADING_TRENDING]        = "急上昇を読み込み中...",
        [STR_LOADING_SHORTS]          = "ショートを読み込み中...",
        [STR_LOADING_MORE]            = "さらに読み込み中...",
        [STR_LOADING_WORD]            = "読み込み中",
        [STR_NO_VIDEO_AVAILABLE]      = "動画がありません",
        [STR_CONSULTING_STREAMS]      = "ストリーム取得中...",

        [STR_HINT_SETTINGS]           = "[D] 移動    [X] 変更    [O] 戻る",
        [STR_HINT_SUBS_LOGIN]         = "[X] ログイン    [D] 移動    [O] 戻る",
        [STR_HINT_HISTORY]            = "[D] 移動    [X] 再生    [S] 履歴削除    [O] 戻る",
        [STR_HINT_MAIN]               = "[D] 移動    [X] 決定    [SEL] 検索    [O] 戻る",
        [STR_HINT_SEARCH_SCREEN]      = "[D] 移動    [X] 決定    [S] 削除    [STA] 検索    [O] 戻る",

        [STR_PLAYER_DESC]             = "概要",
        [STR_PLAYER_SUBSCRIBE]        = "登録",
        [STR_PLAYER_SUBSCRIBED]       = "登録済み",
        [STR_PLAYER_LIVE_BADGE]       = "ライブ",
        [STR_PLAYER_LIVE_WORD]        = "ライブ",
        [STR_PLAYER_VIEWS]            = "回視聴",
        [STR_PLAYER_VIEWERS]          = "人が視聴中",
        [STR_PLAYER_VIEWS_LONG]       = "回視聴",
        [STR_PLAYER_VIDEO_INFO]       = "動画情報",
        [STR_PLAYER_COMMENTS]         = "コメント",
        [STR_PLAYER_COMMENTS_LOADING] = "コメント読み込み中...",
        [STR_PLAYER_COMMENTS_EMPTY]   = "コメントはありません",
        [STR_PLAYER_CLOSE_HINT]       = "[X] または [O] で閉じる",
        [STR_PLAYER_GO_CHANNEL]       = "チャンネルへ",
        [STR_PLAYER_PLAY]             = "再生",
        [STR_PLAYER_STOPPED]          = "再生を停止しました",
        [STR_PLAYER_LOADING_STREAM]   = "ストリーム読み込み中",
        [STR_PLAYER_LOADING_BUFFER]   = "バッファリング中...",
        [STR_PLAYER_STARTING]         = "再生を開始しています...",
        [STR_PLAYER_ERR_VIDEO]        = "動画の読み込みエラー",
        [STR_PLAYER_ERR_LIVE]         = "ライブの読み込みエラー",
        [STR_PLAYER_RETRY]            = "再試行",
        [STR_PLAYER_BACK]             = "戻る",

        [STR_PSET_QUALITY]            = "画質",
        [STR_PSET_QUALITY_TITLE]      = "動画の画質",
        [STR_PSET_LIST_HINT]          = "([X] 一覧)",
        [STR_PSET_AUDIO]              = "音声トラック",
        [STR_PSET_AUDIO_DEFAULT]      = "デフォルト",
        [STR_PSET_AUDIO_ONLY_DEFAULT] = "デフォルト音声のみ",
        [STR_PSET_AUDIO_LANGS_WORD]   = "言語",
        [STR_PSET_SUBS]               = "字幕",
        [STR_PSET_SUBS_OFF]           = "オフ",
        [STR_PSET_SUBS_AVAIL_WORD]    = "件利用可能",
        [STR_PSET_SUBS_LOADING]       = "字幕を読み込み中...",
        [STR_PSET_SUBS_NONE_HINT]     = "字幕はありません    [O] 戻る",
        [STR_PSET_SUBS_UNAVAIL]       = "利用不可",
        [STR_PSET_TIME]               = "再生位置",
        [STR_PSET_CURRENT]            = "現在",
        [STR_PSET_SUBMENU_HINT]       = "[D] 選択    [X] 適用    [O] 戻る",
        [STR_PSET_MAIN_HINT]          = "[D] 移動    [X] 開く / 0:00    [O] 戻る",

        [STR_CH_LIVE]                 = "ライブ",
        [STR_CH_VIDEOS]               = "動画",
        [STR_CH_POSTS]                = "投稿",
        [STR_CH_SHORTS]               = "ショート",
        [STR_CH_MORE_VIDEOS]          = "その他の動画",
        [STR_CH_LOADING]              = "チャンネル読み込み中...",
        [STR_CH_VIEW_DESC]            = "概要を見る",
        [STR_CH_CLOSE]                = "[O] 閉じる",
        [STR_CH_FOOTER_HINT]          = "[D] 移動    [X] 開く    [S] 概要    [O] 戻る",

        [STR_OAUTH_TITLE]             = "YouTubeアカウント (Google OAuth 2.0)",
        [STR_OAUTH_ACTIVE]            = "状態: ログイン済み (InnerTube同期)",
        [STR_OAUTH_SIGNOUT]           = "[X] ログアウト",
        [STR_OAUTH_CONNECTING]        = "Google OAuth 2.0 に接続中...",
        [STR_OAUTH_STEP1]             = "1. スマホやPCのブラウザで次を開いてください:",
        [STR_OAUTH_STEP2]             = "2. 次の連携コードを入力してください:",
        [STR_OAUTH_INTRO]             = "スマホを使ってGoogleアカウントでログイン",
        [STR_OAUTH_GENERATE]          = "[X] 連携コードを生成",
        [STR_OAUTH_FOOTER]            = "[X] 連携 / 実行     [O] キャンセル",

        [STR_TAG_ORIGINAL]            = "オリジナル",
        [STR_TAG_DUBBED]              = "吹替",
        [STR_TAG_AUTO]                = "自動",
        [STR_TAG_TRANSLATED]          = "翻訳",
    },
};

static I18nLang map_vita_system_lang(int sys_lang)
{
    switch (sys_lang) {
        case SCE_SYSTEM_PARAM_LANG_SPANISH:
            return I18N_LANG_ES;
        case SCE_SYSTEM_PARAM_LANG_ENGLISH_US:
        case SCE_SYSTEM_PARAM_LANG_ENGLISH_GB:
            return I18N_LANG_EN;
        case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR:
        case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_PT:
            return I18N_LANG_PT;
        case SCE_SYSTEM_PARAM_LANG_FRENCH:
            return I18N_LANG_FR;
        case SCE_SYSTEM_PARAM_LANG_GERMAN:
            return I18N_LANG_DE;
        case SCE_SYSTEM_PARAM_LANG_ITALIAN:
            return I18N_LANG_IT;
        case SCE_SYSTEM_PARAM_LANG_RUSSIAN:
            return I18N_LANG_RU;
        case SCE_SYSTEM_PARAM_LANG_JAPANESE:
            return I18N_LANG_JA;
        default:
            return I18N_LANG_EN;
    }
}

void i18n_init(void)
{
    SceAppUtilInitParam init_param;
    SceAppUtilBootParam boot_param;
    memset(&init_param, 0, sizeof(init_param));
    memset(&boot_param, 0, sizeof(boot_param));

    int sys_lang = SCE_SYSTEM_PARAM_LANG_ENGLISH_US;
    int init_ret = sceAppUtilInit(&init_param, &boot_param);
    int get_ret = sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &sys_lang);
    if (init_ret >= 0) {
        sceAppUtilShutdown();
    }

    s_sys_lang = (get_ret >= 0) ? map_vita_system_lang(sys_lang) : I18N_LANG_EN;
    if (s_auto_mode) {
        s_active_lang = s_sys_lang;
    }
    vt_log(VT_LOG_INFO, "[i18n] Idioma de consola detectado: sys_id=%d -> %s (activo=%s, auto=%d)",
           sys_lang, s_lang_codes[s_sys_lang], s_lang_codes[s_active_lang], s_auto_mode);
}

I18nLang i18n_get_lang(void)
{
    return s_active_lang;
}

I18nLang i18n_get_system_lang(void)
{
    return s_sys_lang;
}

int i18n_is_auto(void)
{
    return s_auto_mode;
}

void i18n_set_mode_code(const char *code)
{
    if (!code || !code[0] || strcasecmp(code, "auto") == 0) {
        s_auto_mode = 1;
        s_active_lang = s_sys_lang;
        return;
    }
    for (int i = 0; i < I18N_LANG_COUNT; i++) {
        if (strcasecmp(code, s_lang_codes[i]) == 0) {
            s_auto_mode = 0;
            s_active_lang = (I18nLang)i;
            return;
        }
    }
    s_auto_mode = 1;
    s_active_lang = s_sys_lang;
}

const char *i18n_get_mode_code(void)
{
    if (s_auto_mode) return "auto";
    return s_lang_codes[s_active_lang];
}

const char *i18n_get_hl(void)
{
    return s_lang_codes[s_active_lang];
}

const char *i18n_lang_native_name(I18nLang lang)
{
    if (lang < 0 || lang >= I18N_LANG_COUNT) return "English";
    return s_lang_names[lang];
}

void i18n_cycle_lang(void)
{
    if (s_auto_mode) {
        s_auto_mode = 0;
        s_active_lang = I18N_LANG_ES;
    } else if ((int)s_active_lang + 1 < I18N_LANG_COUNT) {
        s_active_lang = (I18nLang)((int)s_active_lang + 1);
    } else {
        s_auto_mode = 1;
        s_active_lang = s_sys_lang;
    }
}

void i18n_format_setting_value(char *out, unsigned int out_sz)
{
    if (!out || out_sz == 0) return;
    if (s_auto_mode) {
        snprintf(out, out_sz, "%s (%s)", i18n_str(STR_AUTO), s_lang_names[s_sys_lang]);
    } else {
        snprintf(out, out_sz, "%s", s_lang_names[s_active_lang]);
    }
}

const char *i18n_str(I18nStrId id)
{
    if (id < 0 || id >= STR_COUNT) return "";
    const char *s = s_strings[s_active_lang][id];
    if (s && s[0]) return s;
    s = s_strings[I18N_LANG_EN][id];
    if (s && s[0]) return s;
    s = s_strings[I18N_LANG_ES][id];
    return s ? s : "";
}
