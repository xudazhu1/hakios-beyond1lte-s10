/* hakios_carrier.c: MCC/MNC -> operator display name table (shared by telephonyd, SpringBoard and Settings). */
#include "hakios_carrier.h"
#include <string.h>
#include <sys/sysctl.h>

struct carrier_name_entry { const char *plmn; const char *name; };
static const struct carrier_name_entry carrier_names[] = {
	{ "20404", "Vodafone" },
	{ "20408", "KPN" },
	{ "20412", "KPN" },
	{ "20416", "T-Mobile" },
	{ "20420", "T-Mobile" },
	{ "20601", "Proximus" },
	{ "20605", "Telenet" },
	{ "20610", "Orange" },
	{ "20620", "Orange" },
	{ "20801", "Orange" },
	{ "20802", "Orange" },
	{ "20810", "SFR" },
	{ "20811", "SFR" },
	{ "20813", "SFR" },
	{ "20820", "Bouygues" },
	{ "20821", "Bouygues" },
	{ "20888", "Bouygues" },
	{ "21401", "Vodafone" },
	{ "21403", "Orange" },
	{ "21404", "Yoigo" },
	{ "21407", "Movistar" },
	{ "21409", "Orange" },
	{ "22201", "TIM" },
	{ "22210", "Vodafone" },
	{ "22250", "Iliad" },
	{ "22288", "WindTre" },
	{ "22299", "WindTre" },
	{ "22801", "Swisscom" },
	{ "22802", "Sunrise" },
	{ "22803", "Salt" },
	{ "22807", "Sunrise" },
	{ "23201", "A1" },
	{ "23202", "A1" },
	{ "23203", "Magenta" },
	{ "23205", "Drei" },
	{ "23210", "Drei" },
	{ "23410", "O2" },
	{ "23415", "Vodafone" },
	{ "23420", "3" },
	{ "23430", "EE" },
	{ "23431", "EE" },
	{ "23433", "EE" },
	{ "23502", "EE" },
	{ "23801", "TDC" },
	{ "23802", "Telenor" },
	{ "23806", "3" },
	{ "23820", "Telia" },
	{ "24001", "Telia" },
	{ "24002", "3" },
	{ "24007", "Tele2" },
	{ "24008", "Telenor" },
	{ "24024", "Tele2" },
	{ "24201", "Telenor" },
	{ "24202", "Telia" },
	{ "24206", "Ice" },
	{ "24212", "Telenor" },
	{ "24403", "DNA" },
	{ "24404", "DNA" },
	{ "24405", "Elisa" },
	{ "24412", "DNA" },
	{ "24414", "Elisa" },
	{ "24421", "Elisa" },
	{ "25001", "MTS" },
	{ "25002", "MTS" },
	{ "25011", "Yota" },
	{ "25020", "Tele2" },
	{ "25099", "Beeline" },
	{ "26201", "Telekom" },
	{ "26202", "Vodafone" },
	{ "26203", "O2" },
	{ "26207", "O2" },
	{ "26208", "O2" },
	{ "26277", "O2" },
	{ "26801", "Vodafone" },
	{ "26803", "NOS" },
	{ "26806", "MEO" },
	{ "26809", "MEO" },
	{ "26891", "Vodafone" },
	{ "27201", "Vodafone" },
	{ "27202", "3" },
	{ "27203", "eir" },
	{ "27205", "3" },
	{ "27211", "Tesco Mobile" },
	{ "28601", "Turkcell" },
	{ "28602", "Vodafone" },
	{ "28603", "Türk Telekom" },
	{ "28604", "Türk Telekom" },
	{ "302370", "Fido" },
	{ "302490", "Freedom Mobile" },
	{ "302500", "Videotron" },
	{ "302520", "Videotron" },
	{ "302610", "Bell" },
	{ "302630", "Bell" },
	{ "302651", "Bell" },
	{ "302660", "MTS" },
	{ "302720", "Rogers" },
	{ "302780", "SaskTel" },
	{ "310004", "Verizon" },
	{ "310010", "Verizon" },
	{ "310012", "Verizon" },
	{ "310013", "Verizon" },
	{ "310030", "AT&T" },
	{ "310070", "AT&T" },
	{ "310120", "Sprint" },
	{ "310150", "AT&T" },
	{ "310170", "AT&T" },
	{ "310200", "T-Mobile" },
	{ "310210", "T-Mobile" },
	{ "310220", "T-Mobile" },
	{ "310230", "T-Mobile" },
	{ "310240", "T-Mobile" },
	{ "310250", "T-Mobile" },
	{ "310260", "T-Mobile" },
	{ "310270", "T-Mobile" },
	{ "310310", "T-Mobile" },
	{ "310380", "AT&T" },
	{ "310410", "AT&T" },
	{ "310490", "T-Mobile" },
	{ "310560", "AT&T" },
	{ "310660", "T-Mobile" },
	{ "310680", "AT&T" },
	{ "310800", "T-Mobile" },
	{ "311480", "Verizon" },
	{ "311490", "T-Mobile" },
	{ "311870", "T-Mobile" },
	{ "312530", "T-Mobile" },
	{ "33402", "AT&T" },
	{ "334020", "Telcel" },
	{ "33403", "Movistar" },
	{ "33405", "AT&T" },
	{ "334050", "AT&T" },
	{ "334070", "AT&T" },
	{ "40401", "Vodafone Idea" },
	{ "40405", "Vodafone Idea" },
	{ "40410", "Airtel" },
	{ "40411", "Jio" },
	{ "40420", "Vodafone Idea" },
	{ "40422", "Jio" },
	{ "40431", "Airtel" },
	{ "40445", "Airtel" },
	{ "405840", "Jio" },
	{ "405854", "Jio" },
	{ "405857", "Jio" },
	{ "42001", "STC" },
	{ "42003", "Mobily" },
	{ "42004", "Zain" },
	{ "42402", "Etisalat" },
	{ "42403", "du" },
	{ "43001", "Etisalat" },
	{ "43002", "du" },
	{ "43101", "Etisalat" },
	{ "44010", "NTT docomo" },
	{ "44020", "SoftBank" },
	{ "44050", "au" },
	{ "44051", "au" },
	{ "44070", "au" },
	{ "45005", "SK Telecom" },
	{ "45006", "LG U+" },
	{ "45008", "KT" },
	{ "45201", "MobiFone" },
	{ "45202", "Vinaphone" },
	{ "45204", "Viettel" },
	{ "45205", "Vietnamobile" },
	{ "45207", "Gmobile" },
	{ "45400", "CSL" },
	{ "45402", "CSL" },
	{ "45403", "3 HK" },
	{ "45404", "3 HK" },
	{ "45406", "SmarTone" },
	{ "45407", "中国移动香港" },
	{ "45408", "中国移动香港" },
	{ "45410", "CSL" },
	{ "45412", "中国移动香港" },
	{ "45413", "中国移动香港" },
	{ "45500", "SmarTone 澳门" },
	{ "45501", "澳门电讯" },
	{ "45502", "中国电信澳门" },
	{ "45503", "3 澳门" },
	{ "46000", "中国移动" },
	{ "46001", "中国联通" },
	{ "46002", "中国移动" },
	{ "46003", "中国电信" },
	{ "46004", "中国移动" },
	{ "46005", "中国电信" },
	{ "46006", "中国联通" },
	{ "46007", "中国移动" },
	{ "46008", "中国移动" },
	{ "46009", "中国联通" },
	{ "46010", "中国联通" },
	{ "46011", "中国电信" },
	{ "46015", "中国广电" },
	{ "46020", "中国广电" },
	{ "46601", "远传电信" },
	{ "46602", "远传电信" },
	{ "46605", "亚太电信" },
	{ "46606", "亚太电信" },
	{ "46688", "中华电信" },
	{ "46692", "中华电信" },
	{ "46697", "台湾大哥大" },
	{ "46699", "台湾之星" },
	{ "50201", "Maxis" },
	{ "50211", "TM" },
	{ "50212", "Maxis" },
	{ "50213", "Maxis" },
	{ "50215", "Celcom" },
	{ "50216", "DiGi" },
	{ "50218", "U Mobile" },
	{ "50219", "Celcom" },
	{ "50501", "Telstra" },
	{ "50502", "Optus" },
	{ "50503", "Vodafone" },
	{ "50571", "Telstra" },
	{ "50572", "Telstra" },
	{ "51001", "Indosat" },
	{ "51008", "Indosat" },
	{ "51009", "Smartfren" },
	{ "51010", "Telkomsel" },
	{ "51011", "XL" },
	{ "51089", "3" },
	{ "51502", "Globe" },
	{ "51503", "Smart" },
	{ "51505", "Sun Cellular" },
	{ "51518", "Smart" },
	{ "52001", "AIS" },
	{ "52003", "AIS" },
	{ "52004", "TrueMove H" },
	{ "52005", "DTAC" },
	{ "52015", "TOT" },
	{ "52047", "TrueMove H" },
	{ "52501", "Singtel" },
	{ "52502", "Singtel" },
	{ "52503", "M1" },
	{ "52505", "StarHub" },
	{ "52506", "StarHub" },
	{ "53001", "Vodafone" },
	{ "53005", "Spark" },
	{ "53024", "2degrees" },
	{ "65501", "Vodacom" },
	{ "65502", "Telkom" },
	{ "65507", "Cell C" },
	{ "65510", "MTN" },
	{ "722010", "Movistar" },
	{ "722070", "Movistar" },
	{ "722310", "Claro" },
	{ "722320", "Claro" },
	{ "722340", "Personal" },
	{ "722341", "Personal" },
	{ "72402", "TIM" },
	{ "72403", "TIM" },
	{ "72404", "TIM" },
	{ "72405", "Claro" },
	{ "72406", "Vivo" },
	{ "72410", "Vivo" },
	{ "72411", "Vivo" },
	{ "72423", "Vivo" },
	{ "72431", "Oi" },
};

const char *
hakios_carrier_name(const char *plmn, char *out, size_t out_size)
{
	if (out == NULL || out_size == 0) {
		return "";
	}
	if (plmn == NULL || *plmn == 0) {
		out[0] = 0;
		return out;
	}
	/* keep the digits only: the kernel and CoreTelephony can hand over separators */
	char digits[8];
	size_t n = 0;
	for (const char *p = plmn; *p != 0 && n + 1 < sizeof(digits); p++) {
		if (*p >= '0' && *p <= '9') {
			digits[n++] = *p;
		}
	}
	digits[n] = 0;
	if (n >= 5) {
		for (size_t i = 0; i < sizeof(carrier_names) / sizeof(carrier_names[0]); i++) {
			if (strcmp(digits, carrier_names[i].plmn) == 0) {
				strlcpy(out, carrier_names[i].name, out_size);
				return out;
			}
		}
	}
	strlcpy(out, digits, out_size);
	return out;
}

const char *
hakios_current_operator(char *out, size_t out_size)
{
	char plmn[16] = "";
	size_t size = sizeof(plmn) - 1;

	if (out == NULL || out_size == 0) {
		return "";
	}
	if (sysctlbyname("kern.hakios.cellular_plmn", plmn, &size, NULL, 0) == 0 && size > 0 && size < sizeof(plmn)) {
		plmn[size] = 0;
		hakios_carrier_name(plmn, out, out_size);
		if (out[0] != 0) {
			return out;
		}
	}
	memset(out, 0, out_size);
	size = out_size - 1;
	if (sysctlbyname("kern.hakios.cellular_operator", out, &size, NULL, 0) != 0 || size == 0) {
		out[0] = 0;
	} else {
		out[out_size - 1] = 0;
		if (size < out_size) {
			out[size] = 0;
		}
		hakios_carrier_name(out, out, out_size);
	}
	return out;
}

const char *
hakios_radio_rat(int radio)
{
	switch (radio) {
	case 8:
		return "LTE";
	case 5:
		return "UMTS";
	case 4:
		return "GSM";
	case 12:
		return "NR";
	default:
		return "";
	}
}

const char *
hakios_radio_mode(int radio)
{
	switch (radio) {
	case 8:
		return "4G";
	case 5:
		return "3G";
	case 4:
		return "2G";
	case 12:
		return "5G";
	default:
		return "";
	}
}
