#include "uwp_rpcn_record.h"
#include <cassert>
#include <string>

int main()
{
	using namespace uwp_rpcn_record;
	for (auto bad : {"", ":", ".", "https://np.rpcs3.net", "x:@", "a:1:2", "a:99999999999999999999", "a:0", "a:65536", "a:1a", "a..b", "x#y", "x\n"})
		assert(!valid_host(bad));
	assert(valid_host("np.rpcs3.net") && valid_host("test.local:65535"));
	const std::string derived(64, 'A'), token(16, 'X');
	const login original{"np.rpcs3.net", "User-1", derived, token};
	const auto bytes = original.encode();
	assert(!bytes.empty() && decode(bytes).encode() == bytes);
	assert(decode(bytes.substr(0, bytes.size() - token.size())).valid());
	assert(!decode(bytes + "\nother").valid());
	assert(!decode(bytes + '\0').valid());
	assert(!decode("plain\ntext\nsecret\n").valid());
	assert(!decode("np.rpcs3.net\n..\n" + derived + "\n").valid());
	assert(!decode("np.rpcs3.net\nUser\n" + derived + "\n" + std::string(16, 'z')).valid());
	assert(!decode("np.rpcs3.net\nUser\n" + std::string(64, 'Z') + "\n").valid());
	assert(recovery_path("E:/RPCS3/dev_hdd0/", "T:/LocalState/") == "E:/RPCS3/Nexia-RPCN.backup");
	assert(recovery_path("T:/RPCS3/dev_hdd0/", "T:/LocalState/").empty());
	assert(recovery_path("E:/RPCS3/../dev_hdd0/", "T:/LocalState/").empty());
	assert(recovery_path("", "T:/LocalState/").empty());
}
