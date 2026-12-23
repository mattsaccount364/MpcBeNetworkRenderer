"""Regenerate the checked-in x64 Visual Studio solution after adding source files."""
from pathlib import Path
import uuid
import xml.etree.ElementTree as ET

ROOT=Path(__file__).resolve().parent.parent
NS='http://schemas.microsoft.com/developer/msbuild/2003'
ET.register_namespace('',NS)
def element(parent,name,attributes=None,text=None):
    result=ET.SubElement(parent,'{'+NS+'}'+name,attributes or {})
    if text is not None: result.text=text
    return result
def relative(path): return str(path.relative_to(ROOT)).replace('/','\\')
base=[relative(p) for p in sorted((ROOT/'third_party/BaseClasses').glob('*.cpp')) if p.stem not in ['stdafx','dllentry','dllsetup']]
projects={
 'DirectShowBase':('StaticLibrary',base,[]),
 'NetworkAudioClient':('StaticLibrary',['windows\\client.cpp'],[]),
 'NetworkAudioRenderer':('DynamicLibrary',['windows\\renderer.cpp','third_party\\BaseClasses\\dllentry.cpp'],['DirectShowBase','NetworkAudioClient']),
 'RendererTests':('Application',['windows\\renderer_tests.cpp','windows\\graph_test.cpp'],['DirectShowBase','NetworkAudioClient']),
 'NetworkProbe':('Application',['windows\\probe.cpp'],['NetworkAudioClient']),
 'CoreTests':('Application',['tests\\core_tests.cpp'],[]),
}
guids={name:'{'+str(uuid.uuid5(uuid.NAMESPACE_URL,'mpc-network-audio/'+name)).upper()+'}' for name in projects}
directory=ROOT/'projects'
directory.mkdir(exist_ok=True)
for name,(kind,sources,references) in projects.items():
    project=ET.Element('{'+NS+'}Project',{'DefaultTargets':'Build'})
    group=element(project,'ItemGroup',{'Label':'ProjectConfigurations'})
    for config in ['Debug','Release']:
        item=element(group,'ProjectConfiguration',{'Include':config+'|x64'})
        element(item,'Configuration',text=config);element(item,'Platform',text='x64')
    group=element(project,'PropertyGroup',{'Label':'Globals'})
    element(group,'ProjectGuid',text=guids[name]);element(group,'RootNamespace',text=name);element(group,'WindowsTargetPlatformVersion',text='10.0')
    element(project,'Import',{'Project':'$(VCTargetsPath)\\Microsoft.Cpp.Default.props'})
    group=element(project,'PropertyGroup',{'Label':'Configuration'})
    element(group,'ConfigurationType',text=kind);element(group,'PlatformToolset',text='v145');element(group,'CharacterSet',text='Unicode')
    element(group,'UseDebugLibraries',text="$(Configuration.Contains('Debug'))")
    element(project,'Import',{'Project':'$(VCTargetsPath)\\Microsoft.Cpp.props'})
    group=element(project,'PropertyGroup')
    element(group,'OutDir',text='$(ProjectDir)..\\out\\x64\\$(Configuration)\\');element(group,'IntDir',text='$(ProjectDir)..\\build\\vs\\$(ProjectName)\\$(Configuration)\\')
    if name=='NetworkAudioRenderer':element(group,'TargetExt',text='.ax')
    group=element(project,'ItemDefinitionGroup')
    compile=element(group,'ClCompile')
    element(compile,'LanguageStandard',text='stdcpp20');element(compile,'PrecompiledHeader',text='NotUsing')
    element(compile,'AdditionalIncludeDirectories',text='$(ProjectDir)..\\include;$(ProjectDir)..\\windows;$(ProjectDir)..\\third_party\\BaseClasses;%(AdditionalIncludeDirectories)')
    element(compile,'PreprocessorDefinitions',text='UNICODE;_UNICODE;USE_STD_STRING;NOMINMAX;WIN32_LEAN_AND_MEAN;_WIN32_WINNT=0x0A00;%(PreprocessorDefinitions)')
    element(compile,'WarningLevel',text='TurnOffAllWarnings' if name=='DirectShowBase' else 'Level4')
    element(compile,'ConformanceMode',text='false' if name=='DirectShowBase' else 'true')
    element(compile,'AdditionalOptions',text='/utf-8 %(AdditionalOptions)')
    for config in ['Debug','Release']:
        element(compile,'RuntimeLibrary',{'Condition':"'$(Configuration)'=='"+config+"'"},'MultiThreadedDebug' if config=='Debug' else 'MultiThreaded')
        element(compile,'Optimization',{'Condition':"'$(Configuration)'=='"+config+"'"},'Disabled' if config=='Debug' else 'MaxSpeed')
        if config=='Debug':element(compile,'PreprocessorDefinitions',{'Condition':"'$(Configuration)'=='Debug'"},'_DEBUG;%(PreprocessorDefinitions)')
    link=element(group,'Link')
    element(link,'AdditionalDependencies',text='strmiids.lib;winmm.lib;ole32.lib;oleaut32.lib;uuid.lib;ws2_32.lib;advapi32.lib;%(AdditionalDependencies)')
    element(link,'GenerateDebugInformation',text='true')
    if kind=='Application':element(link,'SubSystem',text='Console')
    if name=='NetworkAudioRenderer':element(link,'ModuleDefinitionFile',text='$(ProjectDir)..\\windows\\renderer.def')
    group=element(project,'ItemGroup')
    for source in sources:element(group,'ClCompile',{'Include':'..\\'+source})
    if name=='NetworkAudioRenderer':element(group,'ResourceCompile',{'Include':'..\\windows\\renderer.rc'})
    group=element(project,'ItemGroup')
    for header in sorted((ROOT/'include').rglob('*.hpp')):element(group,'ClInclude',{'Include':'..\\'+relative(header)})
    if references:
        group=element(project,'ItemGroup')
        for ref in references:
            item=element(group,'ProjectReference',{'Include':ref+'.vcxproj'});element(item,'Project',text=guids[ref])
    element(project,'Import',{'Project':'$(ProjectDir)Version.targets'})
    element(project,'Import',{'Project':'$(VCTargetsPath)\\Microsoft.Cpp.targets'})
    ET.indent(project,space='  ')
    ET.ElementTree(project).write(directory/(name+'.vcxproj'),encoding='utf-8',xml_declaration=True)
solution=['Microsoft Visual Studio Solution File, Format Version 12.00','# Visual Studio Version 18','VisualStudioVersion = 18.0.0.0','MinimumVisualStudioVersion = 10.0.40219.1']
for name in projects:
    solution += ['Project("{BC8A1FFA-BEE3-4634-8014-F334798102B3}") = "'+name+'", "projects\\'+name+'.vcxproj", "'+guids[name]+'"','EndProject']
solution += ['Global','\tGlobalSection(SolutionConfigurationPlatforms) = preSolution','\t\tDebug|x64 = Debug|x64','\t\tRelease|x64 = Release|x64','\tEndGlobalSection','\tGlobalSection(ProjectConfigurationPlatforms) = postSolution']
for guid in guids.values():
    for config in ['Debug','Release']:
        for suffix in ['ActiveCfg','Build.0']:solution.append('\t\t'+guid+'.'+config+'|x64.'+suffix+' = '+config+'|x64')
solution += ['\tEndGlobalSection','EndGlobal']
(ROOT/'MpcNetworkAudio.sln').write_text('\n'.join(solution)+'\n',encoding='utf-8')

