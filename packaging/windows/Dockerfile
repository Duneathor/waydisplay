# escape=`
# Windows containers, Visual Studio 2022 Build Tools, x64 native client.
FROM mcr.microsoft.com/dotnet/framework/runtime:4.8-windowsservercore-ltsc2022 AS build
SHELL ["powershell.exe", "-NoProfile", "-Command", "$ErrorActionPreference = 'Stop';"]
RUN curl.exe -fSL https://aka.ms/vs/17/release/vs_buildtools.exe -o C:\vs_buildtools.exe; `
    if ($LASTEXITCODE) { exit $LASTEXITCODE }; `
    $p = Start-Process C:\vs_buildtools.exe -Wait -PassThru -ArgumentList `
      '--quiet --wait --norestart --nocache --installPath C:\BuildTools --add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 --add Microsoft.VisualStudio.Component.VC.CMake.Project --add Microsoft.VisualStudio.Component.Windows11SDK.22621'; `
    if ($p.ExitCode -notin 0,3010) { exit $p.ExitCode }
RUN curl.exe -fSL https://github.com/StrawberryPerl/Perl-Dist-Strawberry/releases/download/SP_54231_64bit/strawberry-perl-5.42.3.1-64bit-portable.zip -o perl.zip; `
    if ((Get-FileHash perl.zip).Hash -ne '6a081a811781c30aca51dbc036afd93092af91e3297901f02c17043795a10690') { throw 'Perl checksum mismatch' }; `
    Expand-Archive perl.zip C:\Perl; `
    curl.exe -fSL https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz -o openssl.tar.gz; `
    if ((Get-FileHash openssl.tar.gz).Hash -ne '809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03') { throw 'OpenSSL checksum mismatch' }; `
    tar.exe xzf openssl.tar.gz -C C:\; if ($LASTEXITCODE) { exit $LASTEXITCODE }
SHELL ["cmd", "/S", "/C"]
WORKDIR C:/openssl-3.5.10
RUN set "PATH=C:\Perl\perl\bin;%PATH%" && call C:\BuildTools\Common7\Tools\VsDevCmd.bat -arch=amd64 -host_arch=amd64 && `
    C:\Perl\perl\bin\perl.exe Configure VC-WIN64A no-shared no-tests no-asm no-module no-dso no-autoload-config && nmake build_libs
WORKDIR C:/src
COPY . .
RUN call C:\BuildTools\Common7\Tools\VsDevCmd.bat -arch=amd64 -host_arch=amd64 && `
    cmake -S packaging/windows -B build -DCRYPTO_ROOT=C:/openssl-3.5.10 -G Ninja -DCMAKE_BUILD_TYPE=Release && `
    cmake --build build --target waydisplay-client && `
    cmake --install build --component Client --prefix C:/export && `
    dumpbin /dependents C:\export\waydisplay-client.exe

# A regular Windows stage also works with the classic Windows Docker builder.
FROM mcr.microsoft.com/windows/servercore:ltsc2022 AS artifacts
WORKDIR C:/export
COPY --from=build C:/export/ C:/export/
CMD ["C:\\export\\waydisplay-client.exe", "--help"]
