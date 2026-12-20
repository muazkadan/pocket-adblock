idf_component_register(SRCS "tailnet.cpp"
                       INCLUDE_DIRS "include"
                       REQUIRES core wol sensing
                       PRIV_REQUIRES log microlink)
