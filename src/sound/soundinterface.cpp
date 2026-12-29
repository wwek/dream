#include "soundinterface.h"
#include "../GlobalDefinitions.h"

/* 定义在公共音频源文件中，确保 console / qtconsole / GUI / 测试目标均能正确链接 */
int g_iDreamPcmFd = -1;

CSoundInInterface::~CSoundInInterface()
{
}

CSoundOutInterface::~CSoundOutInterface()
{
}
