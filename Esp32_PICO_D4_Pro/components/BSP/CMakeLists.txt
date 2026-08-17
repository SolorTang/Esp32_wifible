set(src_dirs
            IIC
            OLED
            POWER)

set(include_dirs
            IIC
            OLED
            POWER)

set(requires
            driver)

idf_component_register(SRC_DIRS ${src_dirs} INCLUDE_DIRS ${include_dirs} REQUIRES ${requires})

component_compile_options(-O3 -ffast-math -Wno-error -Wno-format)
