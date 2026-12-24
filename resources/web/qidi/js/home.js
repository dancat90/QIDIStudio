//y30
function OnHomeInit()
{
	//-----Official-----
    TranslatePage();
    UpdateConnectionImage();
}

//y30 按当前语言环境加载不同的连接示意图：
//中文(zh_CN) -> link_connection_CN.png，其它语言 -> link_connection_other.png
function UpdateConnectionImage()
{
    let img = document.getElementById("connectionImg");
    if (!img) return;
    let lang = GetCurrentLang();
    img.src = (lang === "zh_CN") ? "link_connection_CN.png" : "link_connection_other.png";
}


//---------------Global-----------------
window.postMessage = HandleStudio;
