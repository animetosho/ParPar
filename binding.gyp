{
  "variables": {
    "enable_native_tuning%": 1,
    "enable_sanitizer%": 0
  },
  "target_defaults": {
    "conditions": [
      ['target_arch=="ia32"', {
        "msvs_settings": {"VCCLCompilerTool": {"EnableEnhancedInstructionSet": "2"}}
      }],
      ['OS!="win" and enable_native_tuning!=0 and target_arch==host_arch', {
        "variables": {"supports_native%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher.cpp -march=native 2>/dev/null || true)"},
        "conditions": [
          ['supports_native!=""', {
            "cflags": ["-march=native"],
            "xcode_settings": {
              "OTHER_CPLUSPLUSFLAGS": ["-march=native"],
            }
          }]
        ]
      }],
      ['OS!="win"', {
        "variables": {
          "missing_memalign%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -c src/test_alignalloc.cpp -o /dev/null -Werror 2>/dev/null || echo failed)",
          "supports_cpp14%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher.cpp -std=c++14 2>/dev/null || true)"
        },
        "conditions": [
          ['supports_cpp14!=""',
            {"variables": {"cpp_std": ""}},  # use node's default (later versions need C++17 etc)
            {"variables": {"cpp_std": "-std=c++11"}}
          ],
          ['missing_memalign!=""', {
            "defines": ["_POSIX_C_SOURCE=200112L"],
          }],
          ['enable_sanitizer!=1', {
            "configurations": {"Release": {
              "cflags": ["-fomit-frame-pointer"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-fomit-frame-pointer"]
              }
            }},
            "cflags_cc": [">(cpp_std)"]
          }, {
            "cflags": ["-fno-omit-frame-pointer", "-fsanitize=address", "-fsanitize=undefined"],
            "cflags_cc": ["-std=c++17"],
            "ldflags": ["-fsanitize=address", "-fsanitize=undefined"],
            "defines": ["HAS_UBSAN"],
            "xcode_settings": {
              "OTHER_CPLUSPLUSFLAGS": ["-fno-omit-frame-pointer", "-fsanitize=address", "-fsanitize=undefined"],
              "OTHER_LDFLAGS": ["-fsanitize=address", "-fsanitize=undefined"]
            }
          }]
        ]
      }],
    ],
    "defines": ["PARPAR_ENABLE_HASHER_MULTIMD5", "PARPAR_ENABLE_HASHER_MD5CRC", "PARPAR_OPENCL_SUPPORT"],
    "msvs_settings": {"VCCLCompilerTool": {"Optimization": "MaxSpeed"}}
  },
  "targets": [
    {
      "target_name": "parpar_gf",
      "dependencies": [
        "gf16", "gf16_generic", "gf16_sse2", "gf16_ssse3", "gf16_avx", "gf16_avx2", "gf16_avx512", "gf16_vbmi", "gf16_gfni", "gf16_gfni_avx2", "gf16_gfni_avx512", "gf16_bmm", "gf16_neon", "gf16_sha3", "gf16_sve", "gf16_sve2", "gf16_rvv", "gf16_rvv_zvbc",
        "hasher", "hasher_sse2", "hasher_clmul", "hasher_xop", "hasher_bmi1", "hasher_avx2", "hasher_avx512", "hasher_avx512vl", "hasher_armcrc", "hasher_neon", "hasher_neoncrc", "hasher_sve2", "hasher_rvzbc"
      ],
      "sources": [
        "src/gf.cc",
        "gf16/controller.cpp",
        "gf16/controller_cpu.cpp",
        "gf16/controller_ocl.cpp",
        "gf16/controller_ocl_init.cpp",
        "gf16/opencl-include/cl.cpp"
      ],
      "include_dirs": ["gf16", "gf16/opencl-include"],
      "cflags_cc!": ["-fno-exceptions"],
      "defines": ["USE_LIBUV", "PARPAR_LIBDL_SUPPORT"],
      "cflags_cc": ["-fexceptions"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-exceptions"],
        "OTHER_CPLUSPLUSFLAGS": ["-fexceptions"],
        "GCC_ENABLE_CPP_EXCEPTIONS": "YES"
      },
      "msvs_settings": {"VCCLCompilerTool": {"ExceptionHandling": "1"}},
      "conditions": [
        ['enable_sanitizer==1', {
          "variables": {
            "supports_libasan%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher.cpp -static-libasan 2>/dev/null || true)",
            "supports_libsan%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher.cpp -static-libsan 2>/dev/null || true)"
          },
          "conditions": [
            ['supports_libasan!=""', {
              "libraries": ["-static-libasan"]
            }],
            ['supports_libsan!=""', {
              "libraries": ["-static-libsan"]
            }]
          ],
          "cflags_cc": ["-fexceptions", "-std=c++17"]
        }, {
          "conditions": [['OS!="win"', {
            "cflags_cc": ["-fexceptions", ">(cpp_std)"]
          }]]
        }]
      ]
    },
    {
      "target_name": "hasher",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "hasher/hasher.cpp",
        "hasher/hasher_input.cpp",
        "hasher/hasher_md5crc.cpp",
        "hasher/hasher_md5mb.cpp",
        "hasher/hasher_scalar.cpp",
        "hasher/tables.cpp",
        
        "hasher/crc_zeropad.cpp",
        "hasher/md5-final.cpp"
      ],
      "cflags_cc": ["-std=c++11"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}}
    },
    {
      "target_name": "hasher_sse2",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_sse.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64"', {
          "cflags": ["-msse2"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-msse2"],
          }
        }]
      ]
    },
    {
      "target_name": "hasher_clmul",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_clmul.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64"', {
          "cflags": ["-mpclmul", "-msse4.1"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mpclmul", "-msse4.1"],
          }
        }]
      ]
    },
    {
      "target_name": "hasher_xop",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_xop.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64"', {
          "msvs_settings": {"VCCLCompilerTool": {"EnableEnhancedInstructionSet": "3"}},
          "cflags": ["-mxop", "-mavx"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mxop", "-mavx"],
          }
        }]
      ]
    },
    {
      "target_name": "hasher_bmi1",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_bmi1.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64"', {
          "msvs_settings": {"VCCLCompilerTool": {"EnableEnhancedInstructionSet": "3"}},
          "cflags": ["-mpclmul", "-mavx", "-mbmi"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mpclmul", "-mavx", "-mbmi"],
          }
        }]
      ]
    },
    {
      "target_name": "hasher_avx2",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_avx2.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {"supports_avx2%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher_avx2.cpp -mavx2 2>/dev/null || true)"},
          "conditions": [
            ['supports_avx2!=""', {
              "cflags": ["-mavx2"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mavx2"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {"VCCLCompilerTool": {"EnableEnhancedInstructionSet": "3"}}
        }]
      ]
    },
    {
      "target_name": "hasher_avx512",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_avx512.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {"supports_avx512f%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher_avx512.cpp -mavx512f 2>/dev/null || true)"},
          "conditions": [
            ['supports_avx512f!=""', {
              "cflags": ["-mavx512f"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mavx512f"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {
            "VCCLCompilerTool": {"AdditionalOptions": ["/arch:AVX512"], "EnableEnhancedInstructionSet": "0"}
          }
        }]
      ]
    },
    {
      "target_name": "hasher_avx512vl",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_avx512vl.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {
            "supports_avx512vl%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher_avx512vl.cpp -mavx512vl -mavx512bw -mbmi2 -mpclmul 2>/dev/null || true)"
          },
          "conditions": [
            ['supports_avx512vl!=""', {
              "cflags": ["-mavx512vl", "-mavx512bw", "-mbmi2", "-mpclmul"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mavx512vl", "-mavx512bw", "-mbmi2", "-mpclmul"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {"VCCLCompilerTool": {"EnableEnhancedInstructionSet": "3"}}
        }]
      ]
    },
    {
      "target_name": "hasher_armcrc",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_armcrc.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "arm arm64"', {
          "cflags!": ["-march=native"],
          "cflags": ["-march=armv8-a+crc"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
            "OTHER_CPLUSPLUSFLAGS": ["-march=armv8-a+crc"]
          }
        }],
        ['OS!="win" and target_arch=="arm"', {
          "cflags": ["-mfpu=fp-armv8","-fno-lto"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mfpu=fp-armv8","-fno-lto"]
          }
        }]
      ]
    },
    {
      "target_name": "hasher_neon",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_neon.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['OS!="win" and target_arch=="arm"', {
          "cflags": ["-mfpu=neon","-fno-lto"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mfpu=neon","-fno-lto"]
          }
        }],
        ['OS!="win" and target_arch=="arm" and enable_native_tuning==0', {
          "cflags": ["-march=armv7-a"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-march=armv7-a"]
          }
        }]
      ]
    },
    {
      "target_name": "hasher_neoncrc",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_neoncrc.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "arm arm64"', {
          "cflags!": ["-march=native"],
          "cflags": ["-march=armv8-a+crc"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
            "OTHER_CPLUSPLUSFLAGS": ["-march=armv8-a+crc"]
          }
        }],
        ['OS!="win" and target_arch=="arm"', {
          "cflags": ["-mfpu=neon","-fno-lto"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mfpu=neon","-fno-lto"]
          }
        }]
      ]
    },
    {
      "target_name": "hasher_sve2",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_sve2.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch=="arm64" and OS!="win"', {
          "variables": {"supports_sve2%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher_sve2.cpp -march=armv8-a+sve2 2>/dev/null || true)"},
          "conditions": [
            ['supports_sve2!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=armv8-a+sve2"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=armv8-a+sve2"],
              }
            }]
          ]
        }]
      ]
    },
    {
      "target_name": "hasher_rvzbc",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": ["hasher/hasher_rvzbc.cpp"],
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch=="riscv64" and OS!="win"', {
          "variables": {"supports_zbkc%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher_rvzbc.cpp -march=rv64gc_zbkc 2>/dev/null || true)"},
          "conditions": [
            ['supports_zbkc!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=rv64gc_zbkc"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=rv64gc_zbkc"],
              }
            }]
          ]
        }],
        ['target_arch=="riscv32" and OS!="win"', {
          "variables": {"supports_zbkc%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E hasher/hasher_rvzbc.cpp -march=rv32gc_zbkc 2>/dev/null || true)"},
          "conditions": [
            ['supports_zbkc!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=rv32gc_zbkc"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=rv32gc_zbkc"],
              }
            }]
          ]
        }]
      ]
    },
    {
      "target_name": "gf16",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16mul.cpp"
      ],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
        "OTHER_LDFLAGS": []
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}}
    },
    {
      "target_name": "gf16_generic",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_lookup.cpp",
        "gf16/gf_add_generic.cpp",
        "gf16/gf16_cksum_generic.cpp",
        "gf16/gfmat_coeff.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function", "-std=c++03"],
        "OTHER_LDFLAGS": []
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}}
    },
    {
      "target_name": "gf16_sse2",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_xor_sse2.cpp",
        "gf16/gf16_lookup_sse2.cpp",
        "gf16/gf_add_sse2.cpp",
        "gf16/gf16_cksum_sse2.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64"', {
          "cflags": ["-msse2"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-msse2"],
          }
        }],
        ['OS=="win" and target_arch=="x64"', {
          "sources": ["gf16/xor_jit_stub_masm64.asm"]
        }]
      ]
    },
    {
      "target_name": "gf16_ssse3",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_shuffle_ssse3.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64"', {
          "cflags": ["-mssse3"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mssse3"],
          }
        }]
      ]
    },
    {
      "target_name": "gf16_avx",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_shuffle_avx.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64"', {
          "msvs_settings": {"VCCLCompilerTool": {"EnableEnhancedInstructionSet": "3"}},
          "cflags": ["-mavx"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mavx"],
          }
        }]
      ]
    },
    {
      "target_name": "gf16_avx2",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_xor_avx2.cpp",
        "gf16/gf16_shuffle_avx2.cpp",
        "gf16/gf_add_avx2.cpp",
        "gf16/gf16_cksum_avx2.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {"supports_avx2%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_shuffle_avx2.cpp -mavx2 2>/dev/null || true)"},
          "conditions": [
            ['supports_avx2!=""', {
              "cflags": ["-mavx2"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mavx2"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {"VCCLCompilerTool": {"EnableEnhancedInstructionSet": "3"}}
        }],
        ['OS=="win" and target_arch=="x64"', {
          "sources": ["gf16/xor_jit_stub_masm64.asm"]
        }]
      ]
    },
    {
      "target_name": "gf16_avx512",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_xor_avx512.cpp",
        "gf16/gf16_shuffle_avx512.cpp",
        "gf16/gf_add_avx512.cpp",
        "gf16/gf16_cksum_avx512.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {"supports_avx512%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_shuffle_avx512.cpp -mavx512vl -mavx512bw 2>/dev/null || true)"},
          "conditions": [
            ['supports_avx512!=""', {
              "cflags": ["-mavx512vl", "-mavx512bw"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mavx512vl", "-mavx512bw"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {
            "VCCLCompilerTool": {"AdditionalOptions": ["/arch:AVX512"], "EnableEnhancedInstructionSet": "0"}
          }
        }],
        ['OS=="win" and target_arch=="x64"', {
          "sources": ["gf16/xor_jit_stub_masm64.asm"]
        }]
      ]
    },
    {
      "target_name": "gf16_vbmi",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_shuffle_vbmi.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {"supports_vbmi%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_shuffle_vbmi.cpp -mavx512vl -mavx512vbmi 2>/dev/null || true)"},
          "conditions": [
            ['supports_vbmi!=""', {
              "cflags": ["-mavx512vl", "-mavx512vbmi"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mavx512vl", "-mavx512vbmi"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {
            "VCCLCompilerTool": {"AdditionalOptions": ["/arch:AVX512"], "EnableEnhancedInstructionSet": "0"}
          }
        }]
      ]
    },
    {
      "target_name": "gf16_gfni",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_affine_gfni.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {"supports_gfni%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_affine_gfni.cpp -mgfni -mssse3 2>/dev/null || true)"},
          "conditions": [
            ['supports_gfni!=""', {
              "cflags": ["-mgfni", "-mssse3"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mgfni", "-mssse3"],
              }
            }]
          ]
        }]
      ]
    },
    {
      "target_name": "gf16_gfni_avx2",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_affine_avx2.cpp",
        "src/platform_warnings.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {
            "supports_gfni%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_affine_avx2.cpp -mgfni 2>/dev/null || true)",
            "supports_avx2%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_affine_avx2.cpp -mavx2 2>/dev/null || true)"
          },
          "conditions": [
            ['supports_avx2!=""', {
              "cflags": ["-mavx2"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mavx2"],
              }
            }],
            ['supports_gfni!=""', {
              "cflags": ["-mgfni"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mgfni"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {"VCCLCompilerTool": {"EnableEnhancedInstructionSet": "3"}}
        }]
      ]
    },
    {
      "target_name": "gf16_gfni_avx512",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_affine_avx512.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {"supports_gfni_avx512%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_affine_avx512.cpp -mgfni -mavx512vl -mavx512bw 2>/dev/null || true)"},
          "conditions": [
            ['supports_gfni_avx512!=""', {
              "cflags": ["-mgfni", "-mavx512vl", "-mavx512bw"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mgfni", "-mavx512vl", "-mavx512bw"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {
            "VCCLCompilerTool": {"AdditionalOptions": ["/arch:AVX512"], "EnableEnhancedInstructionSet": "0"}
          }
        }]
      ]
    },
    {
      "target_name": "gf16_bmm",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_affine_bmm.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch in "ia32 x64" and OS!="win"', {
          "variables": {"supports_bmm%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_affine_bmm.cpp -mavx512vl -mavx512bmm 2>/dev/null || true)"},
          "conditions": [
            ['supports_bmm!=""', {
              "cflags": ["-mavx512vl", "-mavx512bmm"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS": ["-mavx512vl", "-mavx512bmm"],
              }
            }]
          ]
        }],
        ['target_arch in "ia32 x64" and OS=="win"', {
          "msvs_settings": {
            "VCCLCompilerTool": {"AdditionalOptions": ["/arch:AVX512"], "EnableEnhancedInstructionSet": "0"}
          }
        }]
      ]
    },
    {
      "target_name": "gf16_neon",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_shuffle_neon.cpp",
        "gf16/gf16_clmul_neon.cpp",
        "gf16/gf16_xor_aarch64.cpp",
        "gf16/gf_add_neon.cpp",
        "gf16/gf16_cksum_neon.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['OS!="win" and target_arch=="arm"', {
          "cflags": ["-mfpu=neon","-fno-lto"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-mfpu=neon","-fno-lto"]
          }
        }],
        ['OS!="win" and target_arch=="arm" and enable_native_tuning==0', {
          "cflags": ["-march=armv7-a"],
          "xcode_settings": {
            "OTHER_CPLUSPLUSFLAGS": ["-march=armv7-a"]
          }
        }]
      ]
    },
    {
      "target_name": "gf16_sha3",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_clmul_sha3.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch=="arm64" and OS!="win"', {
          "variables": {"supports_sha3%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_clmul_sha3.cpp -march=armv8.2-a+sha3 2>/dev/null || true)"},
          "conditions": [
            ['supports_sha3!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=armv8.2-a+sha3"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=armv8.2-a+sha3"],
              }
            }]
          ]
        }]
      ]
    },
    {
      "target_name": "gf16_sve",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_shuffle128_sve.cpp",
        "gf16/gf_add_sve.cpp",
        "gf16/gf16_cksum_sve.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch=="arm64" and OS!="win"', {
          "variables": {"supports_sve%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_shuffle128_sve.cpp -march=armv8-a+sve 2>/dev/null || true)"},
          "conditions": [
            ['supports_sve!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=armv8-a+sve"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=armv8-a+sve"],
              }
            }]
          ]
        }]
      ]
    },
    {
      "target_name": "gf16_sve2",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_shuffle128_sve2.cpp",
        "gf16/gf16_shuffle2x128_sve2.cpp",
        "gf16/gf16_shuffle512_sve2.cpp",
        "gf16/gf16_clmul_sve2.cpp",
        "gf16/gf_add_sve2.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch=="arm64" and OS!="win"', {
          "variables": {"supports_sve2%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_shuffle128_sve2.cpp -march=armv8-a+sve2 2>/dev/null || true)"},
          "conditions": [
            ['supports_sve2!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=armv8-a+sve2"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=armv8-a+sve2"],
              }
            }]
          ]
        }]
      ]
    },
    {
      "target_name": "gf16_rvv",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_shuffle128_rvv.cpp",
        "gf16/gf_add_rvv.cpp",
        "gf16/gf16_cksum_rvv.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch=="riscv64" and OS!="win"', {
          "variables": {"supports_rvv%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_shuffle128_rvv.cpp -march=rv64gcv 2>/dev/null || true)"},
          "conditions": [
            ['supports_rvv!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=rv64gcv"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=rv64gcv"],
              }
            }]
          ]
        }],
        ['target_arch=="riscv32" and OS!="win"', {
          "variables": {"supports_rvv%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_shuffle128_rvv.cpp -march=rv32gcv 2>/dev/null || true)"},
          "conditions": [
            ['supports_rvv!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=rv32gcv"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=rv32gcv"],
              }
            }]
          ]
        }]
      ]
    },
    {
      "target_name": "gf16_rvv_zvbc",
      "type": "static_library",
      "defines": ["NDEBUG"],
      "sources": [
        "gf16/gf16_clmul_rvv.cpp"
      ],
      "cflags_cc": ["-Wno-unused-function", "-std=c++03"],
      "xcode_settings": {
        "OTHER_CPLUSPLUSFLAGS": ["-Wno-unused-function"],
        "OTHER_CPLUSPLUSFLAGS!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"]
      },
      "cflags!": ["-fno-omit-frame-pointer", "-fno-tree-vrp", "-fno-strict-aliasing"],
      "msvs_settings": {"VCCLCompilerTool": {"BufferSecurityCheck": "false"}},
      "conditions": [
        ['target_arch=="riscv64" and OS!="win"', {
          "variables": {"supports_rvv_zvbc%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_clmul_rvv.cpp -march=rv64gcv_zvbc1 2>/dev/null || true)"},
          "conditions": [
            ['supports_rvv_zvbc!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=rv64gcv_zvbc1"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=rv64gcv_zvbc1"],
              }
            }]
          ]
        }],
        ['target_arch=="riscv32" and OS!="win"', {
          "variables": {"supports_rvv_zvbc%": "<!(<!(echo ${CXX_target:-${CXX:-c++}}) -MM -E gf16/gf16_clmul_rvv.cpp -march=rv32gcv_zvbc1 2>/dev/null || true)"},
          "conditions": [
            ['supports_rvv_zvbc!=""', {
              "cflags!": ["-march=native"],
              "cflags": ["-march=rv32gcv_zvbc1"],
              "xcode_settings": {
                "OTHER_CPLUSPLUSFLAGS!": ["-march=native"],
                "OTHER_CPLUSPLUSFLAGS": ["-march=rv32gcv_zvbc1"],
              }
            }]
          ]
        }]
      ]
    }
  ]
}
