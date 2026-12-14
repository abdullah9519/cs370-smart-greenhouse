/* test_analysis_stub.c - the analysis API links and the call sequence the hub
 * will use is well-formed. Abdullah replaces/extends this when the real
 * pipeline lands; the contract checks below must keep passing. */
#include <string.h>

#include "analysis.h"
#include "runner.h"

static void test_hub_call_sequence(void)
{
    CHECK_EQ_INT(analysis_init(NULL), 0);

    struct gh_msg m;
    gh_msg_init(&m, GH_SENSOR_SOIL, GH_BACKEND_SIM);
    m.soil_pct = 40.0;
    analysis_feed(&m);
    analysis_sensor_health(GH_SENSOR_LIGHT, GH_STATUS_FAULT);
    analysis_tick(1000000000ull);

    struct gh_report r;
    memset(&r, 0xA5, sizeof r);
    CHECK_EQ_INT(analysis_report(&r), 0);
    for (int i = 0; i < GH_DIAG_COUNT; i++) {
        CHECK((unsigned)r.diag[i].state < GH_STATE_COUNT);
        CHECK(r.diag[i].confidence >= 0.0 && r.diag[i].confidence <= 1.0);
        CHECK(memchr(r.diag[i].reason, '\0', sizeof r.diag[i].reason) != NULL);
    }
    CHECK((unsigned)r.backend < GH_BACKEND_COUNT);

    analysis_free();
}

static void test_report_null(void)
{
    CHECK_EQ_INT(analysis_report(NULL), -1);
}

static void test_free_without_init(void)
{
    analysis_free(); /* must be safe */
    CHECK(1);
}

int main(void)
{
    printf("test_analysis_stub\n");
    RUN(test_hub_call_sequence);
    RUN(test_report_null);
    RUN(test_free_without_init);
    return TEST_REPORT();
}
