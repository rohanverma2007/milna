auto update server-side
```
scp milna       you@your-vps:/tmp/i
scp milna.exe   you@your-vps:/tmp/
sudo mv /tmp/milna     /var/www/milna/milna-macos
sudo mv /tmp/milna.exe /var/www/milna/milna-windows.exe
echo "1.1" | sudo tee /var/www/milna/version    # bump LAST
```
