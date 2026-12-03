@echo off
rem Copyright 2026 Feralthedogg
rem SPDX-License-Identifier: Apache-2.0
rem Licensed under the Apache License, Version 2.0 (the "License");
rem you may not use this file except in compliance with the License.
rem You may obtain a copy of the License at
rem
rem https://www.apache.org/licenses/LICENSE-2.0
rem
rem Unless required by applicable law or agreed to in writing, software
rem distributed under the License is distributed on an "AS IS" BASIS,
rem WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
rem See the License for the specific language governing permissions and
rem limitations under the License.
rem See LICENSE.
setlocal
set "llam_driver=%~dp0..\libexec\llam\managed_driver.py"
if exist "%~dp0preempt\managed_driver.py" set "llam_driver=%~dp0preempt\managed_driver.py"
if not exist "%llam_driver%" (
    echo llam-managed-clang: installed managed driver is unavailable 1>&2
    exit /b 77
)
py -3 "%llam_driver%" %*
exit /b %errorlevel%
