{
  "targets": [
    {
      "target_name": "addon",
      "cflags!": [ "-fno-exceptions" ],
      "cflags_cc!": [ "-fno-exceptions" ],
      "conditions":[
        ["OS=='win'", {
      	  "sources": [ "lib/windows.cc", "lib/ax_binding.cc", "lib/ax_windows.cc" ],
          "libraries": [ "-loleaut32.lib", "-lole32.lib", "-ldwmapi.lib" ]
      	}],
        ["OS=='mac'", {
      	  "sources": [ "lib/macos.mm", "lib/ax_binding.cc", "lib/ax_macos.mm" ],
          "libraries": [ '-framework AppKit', '-framework ApplicationServices' ]
      	}]
      ], 
      "include_dirs": [
        "<!@(node -p \"require('node-addon-api').include\")"
      ],
      'defines': [ 'NAPI_DISABLE_CPP_EXCEPTIONS' ],
      "xcode_settings": {
        "CLANG_CXX_LANGUAGE_STANDARD": "c++17"
      },
      "msvs_settings": {
        "VCCLCompilerTool": {
          "AdditionalOptions": [ "/std:c++17" ]
        }
      },
    }
  ]
}