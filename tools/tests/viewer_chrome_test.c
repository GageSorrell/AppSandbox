#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../src/backend_win/viewer_chrome.h"
#include "../transport/asb_automation.h"

#define CHECK(condition) \
    do { if (!(condition)) { fprintf(stderr, "Line %d: %s\n", __LINE__, #condition); return 1; } } while (0)

int main(void)
{
    ViewerChromeAgent agent = {0};
    const UINT32 work = 42;
    agent.work = work;
    agent.granted = TRUE;
    agent.acknowledged = TRUE;
    CHECK(viewer_agent_command_allowed(&agent, ASB_INPUT_USER_REVOKE, work));
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_CANCEL, work));
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_GRANT, work));
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_REVOKE, 0));
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_REVOKE, work - 1));

    agent.granted = FALSE;
    agent.waiting = TRUE;
    agent.acknowledged = FALSE;
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_GRANT, work));
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_CANCEL, work));
    agent.acknowledged = TRUE;
    CHECK(viewer_agent_command_allowed(&agent, ASB_INPUT_USER_GRANT, work));
    CHECK(viewer_agent_command_allowed(&agent, ASB_INPUT_USER_CANCEL, work));
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_REVOKE, work));

    agent.work++;
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_CANCEL, work));
    CHECK(viewer_agent_command_allowed(&agent, ASB_INPUT_USER_CANCEL, work + 1));
    agent.finished = TRUE;
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_GRANT, work + 1));
    CHECK(!viewer_agent_command_allowed(&agent, ASB_INPUT_USER_CANCEL, work + 1));
    CHECK(!viewer_agent_command_allowed(NULL, ASB_INPUT_USER_GRANT, work));
    puts("PASS viewer agent commands: acknowledged ownership, waiting and finished states, and stale work IDs");
    return 0;
}
