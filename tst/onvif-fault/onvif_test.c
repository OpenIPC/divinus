#include "check.h"
#include "onvif.h"

volatile char graceful = 0, keepRunning = 1;
char chip[16] = "TEST";
struct AppConfig app_config;
NetInfo netinfo;

void network_address(char *address) { strcpy(address, "192.0.2.10"); }

int main(void) {
    char response[8192];
    int respLen;

    /* An operation of a service the device has: ONVIF Core's generic fault
       env:Receiver / ter:ActionNotSupported, as a SOAP 1.2 fault (HTTP 500) */
    respLen = sizeof(response);
    onvif_respond_not_implemented(response, &respLen, true);
    CHECK(respLen == (int)strlen(response));
    CHECK(!strncmp(response, "HTTP/1.1 500 Internal Server Error\r\n", 36));
    CHECK(strstr(response, "Content-Type: application/soap+xml; charset=utf-8\r\n") != NULL);
    CHECK(strstr(response, "<SOAP-ENV:Value>SOAP-ENV:Receiver</SOAP-ENV:Value>") != NULL);
    CHECK(strstr(response, "<SOAP-ENV:Value>ter:ActionNotSupported</SOAP-ENV:Value>\n"
        "        </SOAP-ENV:Subcode>") != NULL);
    CHECK(strstr(response, "xmlns:ter=\"http://www.onvif.org/ver10/error\"") != NULL);
    /* The normative reason of the generic fault */
    CHECK(strstr(response, "<SOAP-ENV:Text xml:lang=\"en\">Optional Action Not Implemented"
        "</SOAP-ENV:Text>") != NULL);
    CHECK(strstr(response, "NoSuchService") == NULL);
    CHECK(strstr(response, "%s") == NULL);
    CHECK(strstr(response, "</SOAP-ENV:Envelope>") != NULL);

    /* A service the device does not have: ter:NoSuchService below it */
    respLen = sizeof(response);
    onvif_respond_not_implemented(response, &respLen, false);
    CHECK(respLen == (int)strlen(response));
    CHECK(strstr(response, "<SOAP-ENV:Value>ter:ActionNotSupported</SOAP-ENV:Value>\n"
        "          <SOAP-ENV:Subcode>\n"
        "            <SOAP-ENV:Value>ter:NoSuchService</SOAP-ENV:Value>\n"
        "          </SOAP-ENV:Subcode>\n"
        "        </SOAP-ENV:Subcode>") != NULL);
    CHECK(strstr(response, "</SOAP-ENV:Envelope>") != NULL);

    /* A buffer too small for it: cut, never overrun */
    char tiny[64], mid[300];
    for (int svc = 0; svc < 2; svc++) {
        respLen = sizeof(tiny);
        onvif_respond_not_implemented(tiny, &respLen, svc);
        CHECK(respLen == (int)sizeof(tiny) - 1 && respLen == (int)strlen(tiny));
    }
    respLen = sizeof(mid);
    onvif_respond_not_implemented(mid, &respLen, false);
    CHECK(respLen == (int)sizeof(mid) - 1 && respLen == (int)strlen(mid));

    CHECK_DONE();
}
