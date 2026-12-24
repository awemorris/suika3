/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Pseudo gettext support.
 */

#if defined(NOCT_USE_TRANSLATION) && defined(NOCT_USE_LIBINTL)

#include <noct/noct.h>
#include <stdio.h>
#include <locale.h>

/* The directory of the message catalogs, which the build gives. */
#ifndef LOCALEDIR
#define LOCALEDIR "/usr/local/share/locale"
#endif

/*
 * Initializes the system locale and message catalog domain.
 */
NOCT_DLL
void
noct_init_locale(void)
{
	/* Binds the libnoct message domain using UTF-8 encoding. */
	setlocale(LC_ALL, "");
	bindtextdomain("libnoct", LOCALEDIR);
	bind_textdomain_codeset("libnoct", "UTF-8");
}

#elif defined(NOCT_USE_TRANSLATION) && !defined(NOCT_USE_LIBINTL)

#include <noct/noct.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>

#ifdef _WIN32
#include <windows.h>
#endif

/*
 * Language code selected for built-in translation lookup.
 *
 * Initialized once by noct_init_locale() and read by noct_get_system_language().
 */
static const char *noct_lang_code = "en";

/*
 * Returns the active language code for built-in translations.
 */
const char *
noct_get_system_language(void)
{
	/* Reports the initialized language code. */
	return noct_lang_code;
}

/*
 * Initializes the active language code from the host locale.
 */
NOCT_DLL
void
noct_init_locale(void)
{
#if !defined(_WIN32)
	const char *locale;

	/* Queries the C locale and falls back to POSIX locale environment variables. */
	locale = setlocale(LC_MESSAGES, "");
	if (locale == NULL || locale[0] == '\0') {
		locale = getenv("LC_ALL");
		if (locale == NULL || locale[0] == '\0') {
			locale = getenv("LC_MESSAGES");
			if (locale == NULL || locale[0] == '\0')
				locale = getenv("LANG");
		}
	}

	/* Maps the detected POSIX locale prefix to a supported translation code. */
	if (locale == NULL || locale[0] == '\0')
		noct_lang_code = "en";
	else if (strncmp(locale, "en_AU", 5) == 0)
		noct_lang_code = "en-au";
	else if (strncmp(locale, "en_GB", 5) == 0)
		noct_lang_code = "en-gb";
	else if (strncmp(locale, "en_NZ", 5) == 0)
		noct_lang_code = "en-nz";
	else if (strncmp(locale, "en_US", 5) == 0)
		noct_lang_code = "en-us";
	else if (strncmp(locale, "en", 2) == 0)
		noct_lang_code = "en";
	else if (strncmp(locale, "fr_CA", 5) == 0)
		noct_lang_code = "fr-ca";
	else if (strncmp(locale, "fr", 2) == 0)
		noct_lang_code = "fr-fr";
	else if (strncmp(locale, "es_ES", 5) == 0)
		noct_lang_code = "es-es";
	else if (strncmp(locale, "es", 2) == 0)
		noct_lang_code = "es-la";
	else if (strncmp(locale, "zh_TW", 5) == 0 ||
		 strncmp(locale, "zh_HK", 5) == 0)
		noct_lang_code = "zh-tw";
	else if (strncmp(locale, "zh", 2) == 0)
		noct_lang_code = "zh-cn";
	else if (strncmp(locale, "ja", 2) == 0)
		noct_lang_code = "ja";
	else if (strncmp(locale, "de", 2) == 0)
		noct_lang_code = "de";
	else if (strncmp(locale, "it", 2) == 0)
		noct_lang_code = "it";
	else if (strncmp(locale, "el", 2) == 0)
		noct_lang_code = "el";
	else if (strncmp(locale, "ru", 2) == 0)
		noct_lang_code = "ru";
	else if (strncmp(locale, "ko", 2) == 0)
		noct_lang_code = "ko";
	else
		noct_lang_code = "en";
#else
	LCID lcid;
	WORD lang_id;
	WORD sublang_id;

	/* Queries the Windows user default locale identifier. */
	lcid = GetUserDefaultLCID();
	lang_id = PRIMARYLANGID(lcid);
	sublang_id = SUBLANGID(lcid);

	/* Maps the Windows language and sublanguage identifiers to a translation code. */
	switch (lang_id) {
	case LANG_ENGLISH:
		switch (sublang_id) {
		case SUBLANG_ENGLISH_US:
			noct_lang_code = "en-us";
			break;
		case SUBLANG_ENGLISH_UK:
			noct_lang_code = "en-gb";
			break;
		case SUBLANG_ENGLISH_AUS:
			noct_lang_code = "en-au";
			break;
		case SUBLANG_ENGLISH_NZ:
			noct_lang_code = "en-nz";
			break;
		default:
			noct_lang_code = "en";
			break;
		}
	case LANG_FRENCH:
		switch (sublang_id) {
		case SUBLANG_FRENCH:
			noct_lang_code = "fr-fr";
			break;
		case SUBLANG_FRENCH_CANADIAN:
			noct_lang_code = "fr-ca";
			break;
		default:
			noct_lang_code = "fr";
			break;
		}
	case LANG_SPANISH:
		switch (sublang_id) {
		case SUBLANG_SPANISH:
			noct_lang_code = "es-es";
			break;
		case SUBLANG_SPANISH_MODERN:
			noct_lang_code = "es-es";
			break;
		default:
			noct_lang_code = "es-la";
			break;
		}
	case LANG_GERMAN:
		noct_lang_code = "de";
		break;
	case LANG_ITALIAN:
		noct_lang_code = "it";
		break;
	case LANG_GREEK:
		noct_lang_code = "el";
		break;
	case LANG_RUSSIAN:
		noct_lang_code = "ru";
		break;
	case LANG_JAPANESE:
		noct_lang_code = "ja";
		break;
	case LANG_CHINESE:
		switch (sublang_id) {
		case SUBLANG_CHINESE_SIMPLIFIED:
			noct_lang_code = "zh-cn";
			break;
		case SUBLANG_CHINESE_HONGKONG:
			noct_lang_code = "zh-tw";
			break;
		case SUBLANG_CHINESE_TRADITIONAL:
			noct_lang_code = "zh-tw";
			break;
		default:
			noct_lang_code = "zh-cn";
			break;
		}
	default:
		noct_lang_code = "en";
		break;
	}
#endif	/* !defined(_WIN32) */
}

#endif	/* defined(NOCT_USE_TRANSLATION) */
