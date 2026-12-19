#pragma once

namespace app {
enum class CommunityPage { Account, Friends, Inbox, Squad, Players, Stats };
void OpenCommunity(CommunityPage page);
}
