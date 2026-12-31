#pragma once

#if defined(RGDS_QA)
static const char* appBuild = "OpenGothic RG DS QA";
#elif defined(RGDS)
static const char* appBuild = "OpenGothic RG DS v0.3.3";
#else
static const char* appBuild = "OpenGothic v1.0 dev";
#endif
