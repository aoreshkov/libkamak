#include <stdio.h>

#include <kamak/http_agent.h>
#include <kamak/kamak.h>

int main(void)
{
    static const char text[] = "{\"ok\":true}";
    kamak_json_doc *doc = NULL;
    kamak_http_agent *agent = NULL;
    kamak_status status = kamak_json_parse(text, sizeof text - 1, NULL, NULL, &doc, NULL);

    if (status != KAMAK_OK) {
        fprintf(stderr, "kamak_json_parse: %s\n", kamak_status_str(status));
        return 1;
    }
    kamak_json_doc_free(doc);

    /* Without libcurl the agent is a stub that returns KAMAK_ERR_UNSUPPORTED. */
    status = kamak_http_agent_create(NULL, NULL, &agent);
    if (status != (KAMAK_HAS_HTTP_CLIENT ? KAMAK_OK : KAMAK_ERR_UNSUPPORTED)) {
        fprintf(stderr, "kamak_http_agent_create: %s\n", kamak_status_str(status));
        return 1;
    }
    kamak_http_agent_destroy(agent);

    printf("libkamak %s, HTTP client: %s\n", kamak_version_string(),
           KAMAK_HAS_HTTP_CLIENT ? "yes" : "no");
    return 0;
}
