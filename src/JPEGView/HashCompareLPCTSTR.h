#pragma once

#include <unordered_map>

// Hash and key-equality for LPCTSTR, used with std::unordered_map
class CHashLPCTSTR
{
public:
	size_t operator( )(const LPCTSTR& Key) const;
};

class CEqualLPCTSTR
{
public:
	bool operator( )(const LPCTSTR& _Key1, const LPCTSTR& _Key2) const {
		return _tcscmp(_Key1, _Key2) == 0;
	}
};
