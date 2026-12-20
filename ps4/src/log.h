#include <sstream>
#include <iostream>

#ifndef LOG_H
#define LOG_H

// 启动步骤打点：每次 fopen("a") 追加写、写完即关，不持常驻句柄，写 /data/dl_boot.log。
// 用于定位启动即崩发生在哪一步（主日志会被 server_start 截断，此文件独立保留全程留痕）。
void boot_log(const char *fmt, ...);

// Logging stuff
extern std::stringstream debugLogStream;

class Log
{
public:
	Log(const std::string &funcName)
	{
		debugLogStream << funcName << ": ";
	}
	
	template <class T>
	Log &operator<<(const T &v)
	{
		debugLogStream << v;
		return *this;
	}
	
	~Log()
	{
		debugLogStream << std::endl;
		printf("%s", debugLogStream.str().c_str());
		
		// Clear the stream
		debugLogStream.str("");
	}
};

#define DEBUGLOG Log(__FUNCTION__)

#endif
